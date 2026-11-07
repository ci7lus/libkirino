// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import Foundation
import XCTest

@testable import KirinoPlayer

final class PlaybackControlMediaTests: XCTestCase, @unchecked Sendable {
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private func fixture(_ id: String) throws -> URL {
    struct Registry: Decodable {
      struct Entry: Decodable {
        let id: String
        let path: String
      }
      let fixtures: [Entry]
    }
    let registry = try JSONDecoder().decode(
      Registry.self,
      from: Data(contentsOf: root.appendingPathComponent(".local/fixtures.json")))
    return URL(fileURLWithPath: try XCTUnwrap(registry.fixtures.first { $0.id == id }).path)
  }
  private func audio(
    _ url: URL, mode: DualMonoSelection, count: Int = 384, channels: UInt32? = nil,
    trackIndex: Int = 0
  ) async throws -> [OwnedMedia] {
    let worker = MediaWorker()
    defer { worker.cancel() }
    var result: [OwnedMedia] = []
    var observed = 0
    var selectedID: PlaybackTrackID? = nil
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(url))), purpose: .prepare,
      service: .automatic, generation: 1
    )
    let receipt = NativeAudioAcknowledgement()
    let selectionDrain = worker.events.consumeSelectionResults { receipt.record($0) }
    defer { selectionDrain.cancel() }
    for await event in worker.events {
      switch event {
      case .catalog(let catalog, _):
        let tracks = catalog.tracks.filter { $0.kind == .audio }
        guard tracks.indices.contains(trackIndex) else {
          worker.cancel()
          throw PlaybackFailure.invalidValue
        }
        let track = tracks[trackIndex]
        selectedID = track.id
        if trackIndex == 1 { inputAssertEqual(track.transport.tsInformation?.pid, 0x102) }
        worker.selectAudio(
          AudioSelectionCommand(
            sourceID: catalog.sourceID, requestRevision: 1,
            target: .specified(track.id), dualMono: mode, position: .invalid))
      case .media(let media, _) where media.kind == .audio:
        let applied = try XCTUnwrap(receipt.result)
        inputAssertEqual(applied.requestRevision, 1)
        inputAssertEqual(media.audioRevision, applied.outputRevision)
        inputAssertEqual(media.trackID, selectedID)
        let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(media.sample))
        let actualChannels = CMAudioFormatDescriptionGetStreamBasicDescription(format)?
          .pointee
          .mChannelsPerFrame
        if channels == nil || channels == actualChannels { result.append(media) }
      case .failed(let failure, _, _, _): XCTFail("native worker failed \(failure)")
      default: break
      }
      worker.events.acknowledgeUnstaged(event)
      observed += 1
      if result.count >= count || observed >= 10000 { break }
    }
    worker.cancel()
    await worker.join()
    inputAssertEqual(result.count, count)
    return result
  }
  private func pcm(_ media: OwnedMedia) throws -> [Float] {
    let block = try XCTUnwrap(CMSampleBufferGetDataBuffer(media.sample))
    var values = [Float](
      repeating: 0, count: CMBlockBufferGetDataLength(block) / MemoryLayout<Float>.size)
    let status = values.withUnsafeMutableBytes {
      CMBlockBufferCopyDataBytes(
        block, atOffset: 0, dataLength: $0.count, destination: $0.baseAddress!)
    }
    inputAssertEqual(status, noErr)
    return values
  }

  func testRealDualMonoMainAndSubReachOwnedPCM() async throws {
    let file = try fixture("broadcast_dual_mono")
    let both = try await audio(file, mode: .default)
    let main = try await audio(file, mode: .main)
    let sub = try await audio(file, mode: .sub)
    var differing = 0
    for index in both.indices {
      let b = try pcm(both[index])
      let m = try pcm(main[index])
      let s = try pcm(sub[index])
      inputAssertEqual(b.count, m.count)
      inputAssertEqual(b.count, s.count)
      inputAssertEqual(
        CMSampleBufferGetPresentationTimeStamp(both[index].sample),
        CMSampleBufferGetPresentationTimeStamp(main[index].sample))
      if m == b && s == b { continue }
      for frame in 0..<(b.count / 2) {
        inputAssertEqual(m[frame * 2], b[frame * 2])
        inputAssertEqual(m[frame * 2 + 1], b[frame * 2])
        inputAssertEqual(s[frame * 2], b[frame * 2 + 1])
        inputAssertEqual(s[frame * 2 + 1], b[frame * 2 + 1])
        if b[frame * 2] != b[frame * 2 + 1] { differing += 1 }
      }
    }
    XCTAssertGreaterThan(differing, 0)
    try await supplyMuted(Array(main.prefix(8)) + Array(sub.prefix(8)))
  }

  func testRealSurroundReachesAppleOutput() async throws {
    let frames = try await audio(
      fixture("broadcast_surround"), mode: .default, count: 16, channels: 6)
    let first = try XCTUnwrap(frames.first)
    let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(first.sample))
    inputAssertEqual(
      CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame, 6)
    try await supplyMuted(frames)
  }

  func testSelectSecondAudioTrackUsesItsNativePackets() async throws {
    let frames = try await audio(
      root.appendingPathComponent(".local/fixtures/p5-multi-audio.ts"), mode: .default,
      count: 16,
      trackIndex: 1)
    inputAssertEqual(Set(frames.map(\.trackID)).count, 1)
    XCTAssertGreaterThan(frames[0].trackID.value, 8191)
    XCTAssertGreaterThan(frames[0].trackID.sourceID.value, 0)
  }

  @OutputActor private func supplyMuted(_ frames: [OwnedMedia]) async throws {
    let surface = await VideoSurface()
    let output = AppleOutput(video: surface.renderer)
    output.setVolume(0.4, muted: true)
    let first = try XCTUnwrap(frames.first)
    await output.flush(at: CMSampleBufferGetPresentationTimeStamp(first.sample), epoch: 1)
    var accepted = 0
    for frame in frames {
      let result = output.enqueueAudio(frame.sample, epoch: 1)
      if result == .accepted {
        accepted += 1
      } else {
        inputAssertEqual(result, .backpressure)
      }
    }
    XCTAssertGreaterThan(accepted, 0)
    output.setRate(1, at: .invalid)
    output.setRate(0, at: .invalid)
  }

  func testRealB24ImageOutlivesNativeWorker() async throws {
    let worker = MediaWorker()
    defer { worker.cancel() }
    var captions: CaptionTimeline?
    var image: CaptionImage?
    var events = 0
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(try fixture("broadcast_surround")))),
      purpose: .prepare,
      service: .automatic, generation: 1)
    let selectionDrain = worker.events.consumeSelectionResults()
    defer { selectionDrain.cancel() }
    for await event in worker.events {
      if case .captions(let timeline, _) = event { captions = timeline }
      if case .media(let media, _) = event, let captions, captions.stats.fed > 0 {
        let time = PlaybackTime(
          CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: 0)
        let rendered = try await captions.render(at: time)
        if !rendered.regions.isEmpty { image = rendered }
      }
      worker.events.acknowledgeUnstaged(event)
      events += 1
      if case .ended = event { break }
      if image != nil || events >= 10000 { break }
    }
    worker.cancel()
    await worker.join()
    let saved = try XCTUnwrap(image)
    XCTAssertGreaterThan(saved.regions.count, 0)
    XCTAssertGreaterThan(
      CFDataGetLength(try XCTUnwrap(saved.regions.first?.image.dataProvider?.data)), 0)
    XCTAssertGreaterThan(captions?.stats.fed ?? 0, 0)
  }
}

private final class NativeAudioAcknowledgement: @unchecked Sendable {
  private let lock = NSLock()
  private var stored: TrackSelectionResult?
  var result: TrackSelectionResult? { lock.withLock { stored } }
  func record(_ value: TrackSelectionResult) { lock.withLock { stored = value } }
}
