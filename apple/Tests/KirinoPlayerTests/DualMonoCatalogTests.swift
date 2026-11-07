// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

final class DualMonoCatalogTests: XCTestCase, @unchecked Sendable {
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
      Registry.self, from: Data(contentsOf: root.appendingPathComponent(".local/fixtures.json")))
    return URL(fileURLWithPath: try XCTUnwrap(registry.fixtures.first { $0.id == id }).path)
  }

  private func pcm(_ sample: CMSampleBuffer) throws -> [Float] {
    let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(sample))
    inputAssertEqual(
      CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame, 2)
    let block = try XCTUnwrap(CMSampleBufferGetDataBuffer(sample))
    var values = [Float](
      repeating: 0, count: CMBlockBufferGetDataLength(block) / MemoryLayout<Float>.size)
    let status = values.withUnsafeMutableBytes {
      CMBlockBufferCopyDataBytes(
        block, atOffset: 0, dataLength: $0.count, destination: $0.baseAddress!)
    }
    inputAssertEqual(status, noErr)
    return values
  }

  func testRealDualMonoCatalogAndRuntimeMainSubPreserveTrackIdentity() async throws {
    enum Mode {
      case original, main, sub
    }
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture("broadcast_dual_mono"))))
    let worker = MediaWorker()
    let acknowledgements = DualMonoAcknowledgements()
    let selections = worker.events.consumeSelectionResults { acknowledgements.record($0) }
    let watchdog = Task {
      try? await Task.sleep(for: .seconds(20))
      if !Task.isCancelled { worker.cancel() }
    }
    defer {
      watchdog.cancel()
      selections.cancel()
      worker.cancel()
    }
    worker.start(source: source, purpose: .prepare, service: .automatic, generation: 1)
    var mode = Mode.original
    var trackID: PlaybackTrackID?
    var dualMonoTrack: PlaybackTrack?
    var originalFrames = 0
    var mainFrames = 0
    var subFrames = 0
    var distinctSourceChannels = false
    var mainHasSignal = false
    var subHasSignal = false
    var mainVideoFrames = 0
    var subVideoFrames = 0
    var observed = 0
    for await event in worker.events {
      switch event {
      case .catalog(let catalog, _):
        if let track = catalog.tracks.first(where: { $0.kind == .audio }) {
          if let trackID { inputAssertEqual(track.id, trackID) } else { trackID = track.id }
          if track.audio?.layout == .dualMono { dualMonoTrack = track }
        }
      case .media(let media, _) where media.kind == .video:
        if mode == .main { mainVideoFrames += 1 }
        if mode == .sub { subVideoFrames += 1 }
      case .media(let media, _) where media.kind == .audio:
        inputAssertEqual(media.trackID, trackID)
        if let track = dualMonoTrack, let values = try? pcm(media.sample) {
          switch mode {
          case .original:
            originalFrames += 1
            distinctSourceChannels =
              distinctSourceChannels
              || stride(
                from: 0, to: values.count - 1, by: 2
              ).contains { values[$0] != values[$0 + 1] }
            if originalFrames >= 8 && distinctSourceChannels {
              worker.selectAudio(
                AudioSelectionCommand(
                  sourceID: track.id.sourceID, requestRevision: 1,
                  target: .specified(track.id), dualMono: .main, position: .invalid))
              mode = .main
            }
          case .main, .sub:
            let revision: UInt64 = mode == .main ? 1 : 2
            if let result = acknowledgements.result(for: revision),
              media.audioRevision == result.outputRevision
            {
              inputAssertEqual(result.appliedTrack, track.id)
              inputAssertEqual(result.appliedRevision, revision)
              inputAssertEqual(result.availability, .available)
              inputAssertFalse(values.isEmpty)
              for frame in stride(from: 0, to: values.count - 1, by: 2) {
                inputAssertEqual(values[frame], values[frame + 1])
              }
              if mode == .main {
                mainFrames += 1
                mainHasSignal = mainHasSignal || values.contains { $0 != 0 }
                if mainFrames >= 16 && mainHasSignal && mainVideoFrames > 0 {
                  worker.selectAudio(
                    AudioSelectionCommand(
                      sourceID: track.id.sourceID, requestRevision: 2,
                      target: .specified(track.id), dualMono: .sub,
                      position: .invalid))
                  mode = .sub
                }
              } else {
                subFrames += 1
                subHasSignal = subHasSignal || values.contains { $0 != 0 }
              }
            }
          }
        }
      case .failed(let failure, _, _, _): XCTFail("native dual-mono worker failed \(failure)")
      default: break
      }
      worker.events.acknowledgeUnstaged(event)
      observed += 1
      if subFrames >= 16 && subHasSignal && subVideoFrames > 0 || observed >= 10000 { break }
      if case .ended = event { break }
    }
    worker.cancel()
    await worker.join()
    XCTAssertNotNil(dualMonoTrack, "the UI requires actual dual-mono catalog metadata")
    inputAssertEqual(dualMonoTrack?.id, trackID)
    inputAssertTrue(distinctSourceChannels)
    XCTAssertGreaterThanOrEqual(mainFrames, 16)
    XCTAssertGreaterThanOrEqual(subFrames, 16)
    inputAssertTrue(mainHasSignal)
    inputAssertTrue(subHasSignal)
    XCTAssertGreaterThan(mainVideoFrames, 0)
    XCTAssertGreaterThan(subVideoFrames, 0)
    if let main = acknowledgements.result(for: 1), let sub = acknowledgements.result(for: 2) {
      XCTAssertGreaterThan(sub.outputRevision, main.outputRevision)
    } else {
      XCTFail("both Main and Sub must be acknowledged on the same worker")
    }
  }

  func testStereoCatalogNeverAdvertisesDualMono() async throws {
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture("avc_stereo"))))
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let watchdog = Task {
      try? await Task.sleep(for: .seconds(20))
      if !Task.isCancelled { worker.cancel() }
    }
    defer {
      watchdog.cancel()
      selections.cancel()
      worker.cancel()
    }
    worker.start(source: source, purpose: .prepare, service: .automatic, generation: 1)
    var audioFrames = 0
    var stereoObserved = false
    var ended = false
    for await event in worker.events {
      switch event {
      case .catalog(let catalog, _):
        for track in catalog.tracks where track.kind == .audio {
          XCTAssertNotEqual(track.audio?.layout, .dualMono)
          stereoObserved = stereoObserved || track.audio?.layout == .stereo
        }
      case .media(let media, _) where media.kind == .audio: audioFrames += 1
      case .failed(let failure, _, _, _): XCTFail("native stereo worker failed \(failure)")
      default: break
      }
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event {
        ended = true
        break
      }
    }
    worker.cancel()
    await worker.join()
    inputAssertTrue(ended)
    inputAssertTrue(stereoObserved)
    XCTAssertGreaterThan(audioFrames, 8)
  }
}

private final class DualMonoAcknowledgements: @unchecked Sendable {
  private let lock = NSLock()
  private var results: [UInt64: TrackSelectionResult] = [:]
  func result(for revision: UInt64) -> TrackSelectionResult? { lock.withLock { results[revision] } }
  func record(_ result: TrackSelectionResult) {
    lock.withLock { results[result.requestRevision] = result }
  }
}
