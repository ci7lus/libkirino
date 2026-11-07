// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class AudioDeliveryTests: XCTestCase, @unchecked Sendable {
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/audio-delivery.ts")
  }

  private func referenceMedia(_ input: URL? = nil) async throws -> [OwnedMedia] {
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let finished = expectation(description: "reference worker decodes finite A/V fixture")
    let consumer = Task {
      var samples: [OwnedMedia] = []
      for await event in worker.events {
        switch event {
        case .media(let media, _): samples.append(media)
        case .ended:
          worker.events.acknowledgeUnstaged(event)
          finished.fulfill()
          return samples
        case .failed(let failure, _, _, _): XCTFail("reference worker failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
      return samples
    }
    defer {
      worker.cancel()
      selections.cancel()
      consumer.cancel()
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(input ?? fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1)
    await fulfillment(of: [finished], timeout: 3)
    worker.cancel()
    selections.cancel()
    await worker.join()
    return await consumer.value
  }

  func testInitialDelayedPMTPreservesValidAACPrefix() async throws {
    let regular = try await referenceMedia().filter { $0.kind == .audio }
    let delayed = try await referenceMedia(
      fixture.deletingLastPathComponent().appendingPathComponent("audio-delayed-pmt.ts")
    ).filter { $0.kind == .audio }
    XCTAssertEqual(delayed.count, 95)
    XCTAssertEqual(delayed.reduce(0) { $0 + CMSampleBufferGetNumSamples($1.sample) }, 97280)
    XCTAssertEqual(
      delayed.map { CMSampleBufferGetPresentationTimeStamp($0.sample) },
      regular.map { CMSampleBufferGetPresentationTimeStamp($0.sample) })
  }

  @OutputActor func testNativeWorkerAudioProgressesPastFullVideoStaging() async throws {
    let reference = try await referenceMedia()
    let videos = reference.filter { $0.kind == .video }
    let audio = reference.filter { $0.kind == .audio }
    let expectedVideoPTS = videos.map { CMSampleBufferGetPresentationTimeStamp($0.sample) }
    let expectedAudioPTS = audio.map { CMSampleBufferGetPresentationTimeStamp($0.sample) }
    let expectedAudioFrames = audio.reduce(0) { $0 + CMSampleBufferGetNumSamples($1.sample) }
    let limits = PlaybackLimits()
    XCTAssertEqual(videos.count, 50)
    XCTAssertGreaterThan(videos.count, limits.maxPendingMedia)
    XCTAssertEqual(audio.count, 95)
    XCTAssertEqual(expectedAudioFrames, 97280)

    let backend = FakeOutput()
    backend.autoComplete = true
    backend.videoResult = .backpressure
    var audioFrames = 0
    backend.onAudioSample = { audioFrames += CMSampleBufferGetNumSamples($0) }
    let worker = MediaWorker(limits: limits)
    defer { worker.cancel() }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    try await session.play()
    let audioDeadline = ContinuousClock.now + .seconds(2)
    while backend.audioPTS.count < expectedAudioPTS.count && ContinuousClock.now < audioDeadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    XCTAssertEqual(
      backend.audioPTS.count, expectedAudioPTS.count,
      "Later AAC must reach the renderer while video remains backpressured")
    XCTAssertEqual(audioFrames, expectedAudioFrames)
    XCTAssertTrue(backend.videoPTS.isEmpty)
    XCTAssertEqual(
      Set(backend.audioPTS.map { CMTimeGetSeconds($0) }).count, backend.audioPTS.count)
    let blocked = await session.observation()
    XCTAssertLessThanOrEqual(blocked.peakPendingBytes, limits.maxPendingBytes)
    XCTAssertLessThanOrEqual(blocked.peakRetainedOutputBytes, limits.maxRetainedOutputBytes)
    XCTAssertEqual(blocked.limitsReached, 0)

    backend.videoResult = .accepted
    _ = await session.pump()
    let drainDeadline = ContinuousClock.now + .seconds(2)
    while (backend.videoPTS.count < expectedVideoPTS.count
      || backend.audioPTS.count < expectedAudioPTS.count)
      && ContinuousClock.now < drainDeadline
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    XCTAssertEqual(
      backend.videoPTS, expectedVideoPTS, "Blocked pictures must be preserved in order")
    XCTAssertEqual(
      backend.audioPTS, expectedAudioPTS, "Every decoded PCM buffer must appear once")
    XCTAssertEqual(audioFrames, expectedAudioFrames)
    let drained = await session.observation()
    XCTAssertEqual(drained.limitsReached, 0)
    XCTAssertEqual(drained.videoFrames, videos.count)
    XCTAssertEqual(drained.audioSamples, expectedAudioFrames)
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }
}
