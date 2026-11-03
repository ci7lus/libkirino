// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// Ordinary playback of a local BS4K MMT recording through the shared worker.
/// The recording is a local fixture that is not distributed.
final class MMTPlaybackTests: XCTestCase, @unchecked Sendable {
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/bs4k-hlg.mmts")
  }

  /// Only formats and times are kept: holding decoded 4K samples would
  /// exhaust the worker's caller-held budget.
  private struct Collected: @unchecked Sendable {
    var audioFormat: CMFormatDescription?
    var videoFormat: CMFormatDescription?
    var audio: [CMTime] = []
    var video: [CMTime] = []
  }

  private func play(
    audio wantedAudio: Int, video wantedVideo: Int, source: PlaybackSourceContext? = nil
  ) async throws -> Collected {
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults { result in
      if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
        print("MMT selection \(result)")
      }
    }
    let enough = expectation(description: "worker delivers MMT audio and video")
    let consumer = Task {
      var collected = Collected()
      var fulfilled = false
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let time = CMSampleBufferGetPresentationTimeStamp(media.sample)
          if media.kind == .audio {
            collected.audioFormat =
              collected.audioFormat ?? CMSampleBufferGetFormatDescription(media.sample)
            collected.audio.append(time)
          }
          if media.kind == .video {
            collected.videoFormat =
              collected.videoFormat ?? CMSampleBufferGetFormatDescription(media.sample)
            collected.video.append(time)
          }
          if !fulfilled, collected.audio.count >= wantedAudio, collected.video.count >= wantedVideo
          {
            fulfilled = true
            enough.fulfill()
          }
        case .failed(let failure, _, _):
          XCTFail("MMT worker failed \(failure)")
        case .ended:
          if !fulfilled { XCTFail("MMT worker ended early") }
        default:
          if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
            print("MMT event \(event)")
          }
        }
        worker.events.acknowledgeUnstaged(event)
      }
      return collected
    }
    worker.start(
      source: try PreparedSource(source ?? PlaybackSourceContext(.file(fixture))),
      purpose: .prepare,
      service: .automatic, generation: 1)
    await fulfillment(of: [enough], timeout: 60)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    return await consumer.value
  }

  func testLocalRecordingDeliversHLGVideoAndStereoAudioTogether() async throws {
    let collected = try await play(audio: 100, video: 20)
    let video = try XCTUnwrap(collected.videoFormat)
    let dimensions = CMVideoFormatDescriptionGetDimensions(video)
    XCTAssertEqual(dimensions.width, 3840)
    XCTAssertEqual(dimensions.height, 2160)
    let audio = try XCTUnwrap(collected.audioFormat)
    let stream = try XCTUnwrap(CMAudioFormatDescriptionGetStreamBasicDescription(audio)?.pointee)
    XCTAssertEqual(stream.mSampleRate, 48000)
    XCTAssertEqual(stream.mChannelsPerFrame, 2)
    for times in [collected.audio, collected.video] {
      XCTAssertTrue(times.allSatisfy { $0.isValid })
      XCTAssertEqual(times, times.sorted(), "presentation order")
    }
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }

  func testAudioOffKeepsVideoAndStopsAudio() async throws {
    let worker = MediaWorker()
    let source = Locked<PlaybackSourceID?>(nil)
    let disabled = expectation(description: "audio selection reports disabled")
    disabled.assertForOverFulfill = false
    let selections = worker.events.consumeSelectionResults { result in
      source.withLock { $0 = $0 ?? result.sourceID }
      if result.availability == .disabled { disabled.fulfill() }
    }
    let videoAfterOff = expectation(description: "video continues after audio OFF")
    let state = Locked((off: false, requested: false, audioAfterOff: 0, videoAfterOff: 0, video: 0))
    let consumer = Task {
      for await event in worker.events {
        if case .media(let media, _) = event {
          var request: PlaybackSourceID?
          state.withLock { s in
            if media.kind == .video { s.video += 1 }
            if s.off {
              if media.kind == .audio {
                s.audioAfterOff += 1
              } else {
                s.videoAfterOff += 1
              }
            }
            if s.videoAfterOff == 20 { videoAfterOff.fulfill() }
            // The source is known only after the first selection result.
            if s.video >= 5 && !s.off && !s.requested, let id = source.withLock({ $0 }) {
              s.requested = true
              request = id
            }
          }
          if let request {
            worker.selectAudio(
              .init(
                sourceID: request, requestRevision: 1, target: .disabled,
                dualMono: .default, position: .init(value: 0, timescale: 1, valid: false)))
          }
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1)
    await fulfillment(of: [disabled], timeout: 60)
    state.withLock { $0.off = true }
    await fulfillment(of: [videoAfterOff], timeout: 60)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    // Offers already published before the command may still arrive once.
    XCTAssertLessThanOrEqual(state.withLock { $0.audioAfterOff }, 1)
  }
  func testByteSeekResumesLaterAudioAndVideo() async throws {
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: fixture.resolvingSymlinksInPath().path)[
        .size]
        as? NSNumber)?.uint64Value)
    let first = try await play(audio: 1, video: 0)
    let start = try XCTUnwrap(first.audio.first)
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let enough = expectation(description: "worker delivers media after byte seek")
    let state = Locked((audio: [CMTime](), video: [CMTime](), done: false))
    let consumer = Task {
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let time = CMSampleBufferGetPresentationTimeStamp(media.sample)
          let fulfil = state.withLock { s -> Bool in
            if media.kind == .audio {
              s.audio.append(time)
            } else if media.kind == .video {
              s.video.append(time)
            }
            guard !s.done, s.audio.count >= 50, s.video.count >= 10 else { return false }
            s.done = true
            return true
          }
          if fulfil { enough.fulfill() }
        case .failed(let failure, _, _): XCTFail("MMT byte seek failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1, seek: .byteOffset(size / 2))
    await fulfillment(of: [enough], timeout: 120)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    let (audio, video) = state.withLock { ($0.audio, $0.video) }
    // The recording is about ten minutes long, so its middle is well past the start.
    XCTAssertGreaterThan(CMTimeGetSeconds(CMTimeSubtract(try XCTUnwrap(audio.first), start)), 60)
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(audio[0], try XCTUnwrap(video.first)))), 1)
  }

  /// The first 48 MB of the recording, served over local HTTP.
  private func prefix() throws -> Data {
    let handle = try FileHandle(forReadingFrom: fixture.resolvingSymlinksInPath())
    defer { try? handle.close() }
    return try XCTUnwrap(try handle.read(upToCount: 48 << 20))
  }

  func testHTTPRecordingDeliversAudioAndVideo() async throws {
    let server = try HTTPFixtureServer(.range, body: try prefix())
    defer { server.stop() }
    let collected = try await play(
      audio: 50, video: 10,
      source: try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    XCTAssertGreaterThanOrEqual(collected.video.count, 10)
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }

  func testHTTPLiveDeliversAudioAndVideo() async throws {
    let server = try HTTPFixtureServer(.live, body: try prefix())
    defer { server.stop() }
    let collected = try await play(
      audio: 50, video: 10,
      source: try PlaybackSourceContext(.http(.init(url: server.url, kind: .live))))
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }
}

private final class Locked<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var value: Value
  init(_ value: Value) { self.value = value }
  func withLock<R>(_ body: (inout Value) -> R) -> R {
    lock.lock()
    defer { lock.unlock() }
    return body(&value)
  }
}
