// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// Compares the recording start derived after a mid-file seek with the
/// head-verified estimate of a contiguous analysis of the same bytes. The TS
/// path comes from KIRINO_BROADCAST_TS; without it the test is skipped.
final class MidSeekRecordingStartFixtureTests: XCTestCase, @unchecked Sendable {
  private static let chunk = 5570 * 188  // just under 1 MiB, packet aligned
  private static let packet = 188
  private static let window: UInt64 = (32 << 20) / 188 * 188
  private static let maxWindow: UInt64 = (64 << 20) / 188 * 188

  private func read(_ file: FileHandle, at offset: UInt64, count: Int) throws -> Data {
    try file.seek(toOffset: offset)
    return try file.read(upToCount: count) ?? Data()
  }

  private func detectPacketSize(_ file: FileHandle) throws -> (size: Int, sync: Int)? {
    let head = try read(file, at: 0, count: 8192)
    for size in [188, 192, 204] {
      for sync in 0..<size where sync + size * 8 < head.count {
        if (0..<8).allSatisfy({ head[head.startIndex + sync + $0 * size] == 0x47 }) {
          return (size, sync)
        }
      }
    }
    return nil
  }

  private func isTOTStart(_ p: Data, at base: Int) -> Bool {
    guard p[base] == 0x47 else { return false }
    let pid = (Int(p[base + 1] & 0x1f) << 8) | Int(p[base + 2])
    guard pid == 0x14, p[base + 1] & 0x40 != 0 else { return false }
    let afc = (p[base + 3] >> 4) & 3
    guard afc & 1 != 0 else { return false }
    var at = base + 4
    if afc == 3 { at += 1 + Int(p[base + 4]) }
    guard at < base + Self.packet else { return false }
    at += 1 + Int(p[at])
    return at < base + Self.packet && p[at] == 0x73
  }

  private func firstTOT(_ file: FileHandle, length: UInt64) throws -> UInt64? {
    var offset: UInt64 = 0
    while offset < length {
      let data = try read(file, at: offset, count: Self.chunk)
      if data.isEmpty { return nil }
      var i = 0
      while i + Self.packet <= data.count {
        if isTOTStart(data, at: data.startIndex + i) { return offset + UInt64(i) }
        i += Self.packet
      }
      offset += UInt64(data.count - data.count % Self.packet)
    }
    return nil
  }

  private func feed(_ analysis: NativeAnalysis, _ file: FileHandle, from: UInt64, to: UInt64) throws
  {
    var offset = from
    while offset < to {
      let want = Int(min(UInt64(Self.chunk), to - offset))
      let data = try read(file, at: offset, count: want)
      if data.isEmpty { break }
      let usable = data.count - data.count % Self.packet
      guard usable > 0 else { break }
      let status = data.withUnsafeBytes {
        kirino_analysis_feed(
          analysis.handle, $0.bindMemory(to: UInt8.self).baseAddress, usable, offset)
      }
      XCTAssertEqual(status, KIRINO_OK, "feed at \(offset)")
      offset += UInt64(usable)
    }
  }

  private func view(_ analysis: NativeAnalysis) -> KirinoRecordingOriginView {
    var v = KirinoRecordingOriginView()
    XCTAssertEqual(kirino_analysis_query_recording_origin(analysis.handle, &v), KIRINO_OK)
    return v
  }

  func testMidSeekMatchesContiguousEstimate() throws {
    let env = ProcessInfo.processInfo.environment["KIRINO_BROADCAST_TS"] ?? ""
    try XCTSkipIf(env.isEmpty, "KIRINO_BROADCAST_TS is not set")
    let url = URL(fileURLWithPath: env)
    try XCTSkipUnless(
      FileManager.default.fileExists(atPath: url.path), "KIRINO_BROADCAST_TS does not exist")
    let file = try FileHandle(forReadingFrom: url)
    defer { try? file.close() }
    let length = try file.seekToEnd()
    let detected = try XCTUnwrap(detectPacketSize(file), "no TS sync pattern found")
    try XCTSkipUnless(
      detected.size == Self.packet && detected.sync == 0,
      "packet size \(detected.size) sync \(detected.sync) is not 188 at offset 0")

    let tot = try XCTUnwrap(firstTOT(file, length: length), "no TOT packet in the recording")
    let identity = try SourceIdentity()

    // Head analysis stops before the first TOT, so only the seek can supply a date.
    let headAnalysis = try NativeAnalysis(
      identity: identity, transport: .ts, service: .automatic, observeClock: true)
    try feed(headAnalysis, file, from: 0, to: tot)
    let headView = view(headAnalysis)
    let headDiag =
      "first TOT at \(tot) media_origin_valid=\(headView.media_origin.valid) head_coverage=\(headView.head_coverage) state=\(headView.state)"
    XCTAssertTrue(
      headView.media_origin.valid, "head origin incomplete before the first TOT: \(headDiag)")
    XCTAssertEqual(headView.state, KIRINO_RECORDING_ORIGIN_PENDING, headDiag)
    let headOrigin = try XCTUnwrap(NativeRecordingOrigin(analysis: headAnalysis.handle), headDiag)
    XCTAssertNil(headOrigin.information.estimatedDate, headDiag)

    // Seeked analysis: the seed carries the media origin; bytes start at 50%.
    let start = UInt64(Self.packet) * (length / 2 / UInt64(Self.packet))
    XCTAssertGreaterThan(start, tot)
    let seeked = try NativeAnalysis(
      identity: identity, transport: .ts, service: .automatic, observeClock: true,
      origin: headOrigin, policy: AssumedContinuityPolicy(enabled: true, elapsedLimit: nil))
    let seededView = view(seeked)
    XCTAssertNil(
      RecordingStartInformation(seededView).estimatedDate,
      "seeded analysis must start without an estimate")
    var end = start
    var seekView = seededView
    // The 32 MiB window is always fed; it extends in 1 MiB steps up to 64 MiB until an estimate exists.
    let limit = min(start + Self.maxWindow, length)
    while end < min(start + Self.window, length)
      || (seekView.state != KIRINO_RECORDING_ORIGIN_ESTIMATED && end < limit)
    {
      let cap =
        seekView.state == KIRINO_RECORDING_ORIGIN_ESTIMATED
        ? min(start + Self.window, length) : limit
      let target = min(end + UInt64(Self.chunk), cap)
      try feed(seeked, file, from: end, to: target)
      end = target
      seekView = view(seeked)
    }
    let seekInfo = RecordingStartInformation(seekView)
    let seekDiag =
      "seek start=\(start) end=\(end) state=\(seekView.state) reliability=\(seekView.reliability) reason=\(seekView.reason) precision=\(seekView.precision)"
    XCTAssertEqual(
      seekInfo.state, .estimated, "no TOT followed by a PCR in the extended window: \(seekDiag)")
    XCTAssertEqual(seekInfo.reliability, .continuityAssumed, seekDiag)

    // Control: contiguous bytes from offset 0 over the same range. The head-verified
    // estimate is read as soon as it is first bounded; the recording may later lose
    // continuity, which keeps the scalar and clears the bounds.
    let control = try NativeAnalysis(
      identity: identity, transport: .ts, service: .automatic, observeClock: true)
    var bounded: RecordingStartInformation?
    var cursor: UInt64 = 0
    while cursor < end {
      let next = min(cursor + 2000 * UInt64(Self.packet), end)
      try feed(control, file, from: cursor, to: next)
      cursor = next
      if bounded == nil {
        let info = RecordingStartInformation(view(control))
        if info.state == .estimated, info.lowerBound != nil, info.upperBound != nil {
          bounded = info
        }
      }
    }
    let controlFinal = RecordingStartInformation(view(control))
    let finalDiag =
      "control final state=\(controlFinal.state) reliability=\(controlFinal.reliability) precision=\(controlFinal.precision) reason=\(controlFinal.reason)"
    let controlInfo = try XCTUnwrap(
      bounded, "control never produced a bounded estimate: \(finalDiag)")
    let controlDiag =
      "control reliability=\(controlInfo.reliability) head_coverage=\(controlInfo.headCoverage)"
    XCTAssertEqual(controlInfo.reliability, .headVerified, controlDiag)
    XCTAssertEqual(controlFinal.reliability, .headVerified, finalDiag)

    let seekDate = try XCTUnwrap(seekInfo.estimatedDate, seekDiag)
    let controlDate = try XCTUnwrap(controlInfo.estimatedDate, controlDiag)
    let seekLo = try XCTUnwrap(seekInfo.lowerBound, seekDiag)
    let seekHi = try XCTUnwrap(seekInfo.upperBound, seekDiag)
    let controlLo = try XCTUnwrap(controlInfo.lowerBound, controlDiag)
    let controlHi = try XCTUnwrap(controlInfo.upperBound, controlDiag)
    let summary =
      "\(seekDiag) seek=[\(seekLo.timeIntervalSince1970), \(seekHi.timeIntervalSince1970)) mid=\(seekDate.timeIntervalSince1970); "
      + "\(controlDiag) control=[\(controlLo.timeIntervalSince1970), \(controlHi.timeIntervalSince1970)) mid=\(controlDate.timeIntervalSince1970); "
      + "\(finalDiag) final_mid=\(controlFinal.estimatedDate.map { $0.timeIntervalSince1970 } ?? .nan); packet=188 first_tot=\(tot) length=\(length)"
    print("MidSeekRecordingStart: \(summary)")
    XCTAssertTrue(seekLo < controlHi && controlLo < seekHi, "ranges do not intersect: \(summary)")
    XCTAssertLessThan(
      abs(seekDate.timeIntervalSince(controlDate)), 1, "midpoints differ: \(summary)")
    if let finalDate = controlFinal.estimatedDate {
      XCTAssertLessThan(
        abs(seekDate.timeIntervalSince(finalDate)), 1, "final control midpoint differs: \(summary)")
    }
  }
}
