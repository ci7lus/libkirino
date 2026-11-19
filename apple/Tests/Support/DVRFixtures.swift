import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

@testable import KirinoPlayer

actor DVRHeaderGate {
  private var pending: CheckedContinuation<Void, Never>?
  private var released = false
  private(set) var calls = 0
  func headers() async -> [String: String] {
    calls += 1
    if !released { await withCheckedContinuation { pending = $0 } }
    return ["X-Open": String(calls)]
  }
  func blockNext() { released = false }
  func release() {
    released = true
    pending?.resume()
    pending = nil
  }
}

func dvrTransport() -> Data {
  var fixture = InformationFixture()
  for frame in 0..<16 {
    fixture.add(0, InformationFixture.section(0, 42, [0, 100, 0xe1, 0]))
    fixture.add(0x100, InformationFixture.section(2, 100, [0xe1, 1, 0xf0, 0, 2, 0xe1, 1, 0xf0, 0]))
    let pts = UInt64(90000 + frame * 90000)
    var pcr = [UInt8](repeating: 255, count: 188)
    pcr.replaceSubrange(
      0..<12,
      with: [
        0x47, 1, 1, 0x20 | (fixture.continuity[0x101, default: 0] & 15),
        183, 0x10, UInt8(truncatingIfNeeded: pts >> 25), UInt8(truncatingIfNeeded: pts >> 17),
        UInt8(truncatingIfNeeded: pts >> 9), UInt8(truncatingIfNeeded: pts >> 1),
        UInt8((pts & 1) << 7) | 0x7e, 0,
      ])
    fixture.data.append(contentsOf: pcr)
    let payload: [UInt8] = [
      0, 0, 1, 0xb3, 0x2d, 1, 0xe0, 0x33, 255, 255, 0xe0, 0x18,
      0, 0, 1, 0xb5, 0x14, 0x8a, 0, 1, 0, 0, 0, 0, 1, 0xb8, 0, 8, 0, 0x40,
      0, 0, 1, 0, 0, 15, 255, 0xf8, 0, 0, 1, 0xb7,
    ]
    let pes: [UInt8] =
      [
        0, 0, 1, 0xe0, 0, UInt8(8 + payload.count), 0x80, 0x80, 5,
        UInt8(0x21 | ((pts >> 29) & 14)), UInt8(truncatingIfNeeded: pts >> 22),
        UInt8(((pts >> 14) & 254) | 1), UInt8(truncatingIfNeeded: pts >> 7),
        UInt8(((pts << 1) & 254) | 1),
      ] + payload
    let cc = fixture.continuity[0x101, default: 0]
    fixture.continuity[0x101] = cc &+ 1
    var packet: [UInt8] = [0x47, 0x41, 1, 0x30 | (cc & 15), UInt8(183 - pes.count), 0]
    packet += Array(repeating: 255, count: 188 - pes.count - packet.count)
    packet += pes
    fixture.data.append(contentsOf: packet)
  }
  return fixture.data
}

final class DVRPlaybackHarness: @unchecked Sendable {
  let server: HTTPFixtureServer
  let input: LiveInputSession
  let dvr: DVRSession
  let session: PlaybackSession
  let output: AppleOutput
  let data: Data
  let headerGate: DVRHeaderGate
  init(
    futureBytes: Int = 4 * 1024 * 1024, fixture: String = "avc-stereo",
    reconnectTimestampOffset: UInt64? = nil, snapshotBytes: Int = 2 << 20,
    readerBytes: Int = 262144, indexEntries: Int = 8192, minimumVideoHeight: Int? = nil
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let fixtureData = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/\(fixture).ts"))
    data = fixtureData
    server = try HTTPFixtureServer(
      .persistent, body: fixtureData,
      reconnectBody: reconnectTimestampOffset.map { dvrShiftedTimestamps(fixtureData, ticks: $0) })
    let gate = DVRHeaderGate()
    headerGate = gate
    input = try LiveInputSession(
      request: HTTPRequest(
        url: server.url, kind: .live,
        headers: { await gate.headers() }),
      configuration: .init(
        maxTotalBytes: 128 * 1024 * 1024,
        liveReaderBytes: 4 * 1024 * 1024, dvrIngressBytes: 4 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    limits.indexEntries = indexEntries
    limits.snapshotBytes = snapshotBytes
    limits.readerBytes = readerBytes
    dvr = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count + 188,
          futureBufferBytes: futureBytes), resourceLimits: limits))
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        guard let backend else { return }
        backend.displayedSample = sample
        let time = CMSampleBufferGetPresentationTimeStamp(sample)
        if CMTimeCompare(time, backend.currentTime) > 0 { backend.currentTime = time }
      }
      return AppleOutput(backend: backend)
    }
    self.output = output
    session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    if let minimumVideoHeight { try await session.setMinimumVideoHeight(minimumVideoHeight) }
    let input = input
    let dvr = dvr
    let session = session
    async let capture: Void = dvr.start(input)
    async let playback = session.prepare(input)
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 72 * 1024 * 1024, ContinuousClock.now < deadline
    { await Task.yield() }
    await gate.release()
    _ = try await (capture, playback)
  }
}

func dvrShiftedTimestamps(_ data: Data, ticks: UInt64) -> Data {
  var bytes = [UInt8](data)
  let mask: UInt64 = (1 << 33) - 1
  func shift(_ start: Int) {
    let value =
      ((UInt64(bytes[start] & 14)) << 29)
      | (UInt64(bytes[start + 1]) << 22) | (UInt64(bytes[start + 2] & 254) << 14)
      | (UInt64(bytes[start + 3]) << 7) | UInt64(bytes[start + 4] >> 1)
    let next = (value + ticks) & mask
    bytes[start] = (bytes[start] & 0xf1) | UInt8((next >> 29) & 14)
    bytes[start + 1] = UInt8(truncatingIfNeeded: next >> 22)
    bytes[start + 2] = UInt8((next >> 14) & 254) | 1
    bytes[start + 3] = UInt8(truncatingIfNeeded: next >> 7)
    bytes[start + 4] = UInt8((next << 1) & 254) | 1
  }
  for start in stride(from: 0, through: bytes.count - 188, by: 188) {
    guard bytes[start] == 0x47 else { continue }
    let adaptation = (bytes[start + 3] >> 4) & 3
    var payload = start + 4
    if adaptation == 2 || adaptation == 3 {
      let count = Int(bytes[start + 4])
      if count >= 7, bytes[start + 5] & 0x10 != 0 {
        let p = start + 6
        let base =
          (UInt64(bytes[p]) << 25) | (UInt64(bytes[p + 1]) << 17)
          | (UInt64(bytes[p + 2]) << 9) | (UInt64(bytes[p + 3]) << 1) | UInt64(bytes[p + 4] >> 7)
        let next = (base + ticks) & mask
        bytes[p] = UInt8(truncatingIfNeeded: next >> 25)
        bytes[p + 1] = UInt8(truncatingIfNeeded: next >> 17)
        bytes[p + 2] = UInt8(truncatingIfNeeded: next >> 9)
        bytes[p + 3] = UInt8(truncatingIfNeeded: next >> 1)
        bytes[p + 4] = (bytes[p + 4] & 0x7f) | UInt8((next & 1) << 7)
      }
      payload += count + 1
    }
    guard adaptation == 1 || adaptation == 3, bytes[start + 1] & 0x40 != 0,
      payload + 14 <= start + 188,
      bytes[payload] == 0, bytes[payload + 1] == 0, bytes[payload + 2] == 1,
      bytes[payload + 7] & 0x80 != 0
    else { continue }
    shift(payload + 9)
    if bytes[payload + 7] & 0xc0 == 0xc0, payload + 19 <= start + 188 { shift(payload + 14) }
  }
  return Data(bytes)
}

func dvrEnterWindow(
  _ scope: OpaquePointer, _ position: inout KirinoDVRPosition,
  _ window: inout KirinoDVRWindowResult
) -> KirinoStatus {
  var ticket: OpaquePointer?
  let status = kirino_dvr_entry_prepare(scope, &position, &ticket, nil)
  guard status == KIRINO_OK else { return status }
  defer { kirino_dvr_entry_release(ticket) }
  var result = KirinoDVREntryResult()
  let committed = kirino_dvr_entry_commit(ticket, &result, nil)
  window = result.window
  kirino_dvr_reader_release(result.reader)
  kirino_dvr_snapshot_release(result.snapshot)
  return committed
}
