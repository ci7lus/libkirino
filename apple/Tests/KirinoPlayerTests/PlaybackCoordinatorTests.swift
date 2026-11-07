// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import XCTest

@testable import KirinoPlayer

final class PlaybackCoordinatorTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func output() -> AppleOutput {
    let backend = FakeOutput()
    backend.autoComplete = true
    return AppleOutput(backend: backend)
  }

  func testAudioOnlyAndVideoOnlyReadyWithoutSIOrCaptions() async throws {
    for kind in [PlaybackTrack.Kind.audio, .video] {
      let worker = FakeMediaWorker(kinds: [kind])
      let output = await output()
      let session = PlaybackSession(output: output, workerFactory: { worker })
      let catalog = try await session.prepare(
        PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
      inputAssertEqual(catalog.tracks.map(\.kind), [kind])
      inputAssertEqual(await session.state, .ready)
      await session.stop()
    }
  }

  func testUnavailableServiceFailsPrepare() async {
    let worker = FakeMediaWorker()
    let output = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    do {
      _ = try await session.prepare(
        PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))), service: .ts(serviceID: 2))
      XCTFail("unavailable service prepared")
    } catch { inputAssertEqual(error as? PlaybackFailure, .unavailableService) }
    inputAssertEqual(await session.state, .failed)
    await session.stop()
  }

  func testStopRejectsLateResultsAndPreservesSeparateEpoch() async throws {
    let worker = FakeMediaWorker()
    let output = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let oldGeneration = await session.generation
    let oldEpoch = await session.epoch
    await session.stop()
    _ = await session.receive(.catalog(catalog, generation: oldGeneration))
    _ = await session.receive(.failed(.failed(code: 99), generation: oldGeneration))
    inputAssertEqual(await session.state, .idle)
    inputAssertEqual(await session.acceptedStaleEvents, 0)
    let currentGeneration = await session.generation
    XCTAssertGreaterThan(currentGeneration, oldGeneration)
    let currentEpoch = await session.epoch
    XCTAssertGreaterThan(currentEpoch, oldEpoch)
  }

  func testPreparePlayPauseStopStates() async throws {
    let worker = FakeMediaWorker()
    let output = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    try await session.play()
    inputAssertEqual(await session.state, .playing)
    await session.pause()
    inputAssertEqual(await session.state, .paused)
    await session.stop()
    inputAssertEqual(await session.state, .idle)
  }

  @OutputActor func testPauseDuringAnchorFlushDoesNotRestartClock() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    let worker = FakeMediaWorker(kinds: [.video])
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let sample = try SyntheticSamples.video(at: CMTime(value: 5, timescale: 1))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .video, trackID: .fixture(100), nativeEpoch: 0,
          formatID: 1,
          bytes: 12288),
        generation: generation))
    backend.autoComplete = false
    let playing = Task { try await session.play() }
    inputAssertTrue(await backend.waitForFlush())
    await session.pause()
    backend.completeFlush()
    try await playing.value
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(backend.rate, 0)
    backend.autoComplete = true
    await session.stop()
  }

  @OutputActor func testConcurrentPumpDoesNotEnqueuePendingSampleTwice() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.video])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(), kind: .video, trackID: .fixture(100),
          nativeEpoch: 0,
          formatID: 1, bytes: 12288), generation: generation))
    backend.autoComplete = false
    let playing = Task { try await session.play() }
    inputAssertTrue(await backend.waitForFlush())
    let returned = expectation(
      description: "concurrent pump returns without taking pending media")
    let duplicate = Task {
      _ = await session.pump()
      returned.fulfill()
    }
    await fulfillment(of: [returned], timeout: 0.5)
    backend.autoComplete = true
    backend.completeFlush()
    try await playing.value
    await duplicate.value
    inputAssertEqual(backend.videoPTS.count, 1)
    await session.stop()
  }

  func testRealWorkerDrainsProgressiveAndInterlacedExactlyOnce() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    for (fixture, expectedVideo) in [
      ("avc-stereo", 25), ("p3-interlaced", 12), ("p3-video-only", 25), ("p3-audio-only", 0),
    ] {
      let worker = MediaWorker()
      worker.start(
        source: try PreparedSource(
          PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/\(fixture).ts")))
        ),
        purpose: .prepare, service: .automatic,
        generation: 41)
      var videos = 0
      var audioSamples = 0
      var ended = false
      var first: OwnedMedia?
      var firstHash: UInt64 = 0
      var last = CMTime.invalid
      let selectionDrain = worker.events.consumeSelectionResults()
      defer { selectionDrain.cancel() }
      for await event in worker.events {
        switch event {
        case .media(let media, let generation):
          inputAssertEqual(generation, 41)
          if media.kind == .video {
            videos += 1
            let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
            if last.isNumeric { XCTAssertGreaterThan(CMTimeCompare(pts, last), 0) }
            last = pts
            if first == nil {
              first = media
              firstHash = pixelHash(media.sample)
            }
          } else {
            audioSamples += CMSampleBufferGetNumSamples(media.sample)
          }
        case .ended: ended = true
        case .failed(let failure, _, _, _): XCTFail("worker failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
        if ended { break }
      }
      worker.cancel()
      await worker.join()
      inputAssertTrue(ended)
      inputAssertEqual(videos, expectedVideo)
      if fixture == "avc-stereo" || fixture == "p3-audio-only" {
        inputAssertEqual(audioSamples, 49152)
      }
      if let first { inputAssertEqual(pixelHash(first.sample), firstHash) }
    }
  }

  func testRealFilePlaybackSuppliesSynchronizedAppleOutput() async throws {
    let surface = await VideoSurface()
    let output = await OutputActor.run {
      let backend = AppleRendererBackend(video: surface.renderer)
      backend.audio.isMuted = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let advanced = expectation(description: "common output clock advances after media supply")
    let stream = try await session.observeInformation([.progress])
    let monitoring = Task {
      var first: CMTime?
      for try await delivery in stream {
        guard case .progress(let snapshot) = delivery.values.first else { continue }
        let position = snapshot.mediaTime
        if position.valid {
          if first == nil { first = position.cmTime }
          let suppliedVideo = await session.deliveredVideoFrames
          let suppliedAudio = await session.deliveredAudioSamples
          if CMTimeGetSeconds(CMTimeSubtract(position.cmTime, first!)) >= 0.05
            && suppliedVideo > 0
            && suppliedAudio > 0
          {
            advanced.fulfill()
            return
          }
        }
      }
    }
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))))
    try await session.play()
    await fulfillment(of: [advanced], timeout: 5)
    let videos = await session.deliveredVideoFrames
    let audio = await session.deliveredAudioSamples
    XCTAssertGreaterThan(videos, 0)
    XCTAssertGreaterThan(audio, 0)
    inputAssertEqual(await output.audioEpoch, await output.videoEpoch)
    await session.stop()
    monitoring.cancel()
  }

  @OutputActor func testOutputBackpressureKeepsPendingSampleAndPTSGap() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.videoResult = .backpressure
    let worker = FakeMediaWorker(kinds: [.video])
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    func event(_ seconds: Int64) throws -> WorkerEvent {
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(at: CMTime(value: seconds, timescale: 1)),
          kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288),
        generation: generation)
    }
    let first = try event(2)
    let second = try event(5)
    inputAssertTrue(await session.receive(first))
    inputAssertFalse(await session.receive(second))
    try await session.play()
    inputAssertEqual(backend.videoPTS.count, 0)
    inputAssertFalse(await session.receive(second))
    inputAssertEqual(await session.peakPendingBytes, 24576)
    backend.videoResult = .accepted
    _ = await session.pump()
    inputAssertTrue(await session.receive(second))
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 2, timescale: 1), CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  func testCancelReleasesWorkerBlockedOnOwnedDelivery() async throws {
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    defer { selections.cancel() }
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts")))),
      purpose: .prepare, service: .automatic,
      generation: 9)
    var iterator = worker.events.makeAsyncIterator()
    guard case .catalog = await iterator.next() else {
      XCTFail("catalog missing")
      worker.cancel()
      return
    }
    worker.events.acknowledge()
    var receivedMedia = false
    while let event = await iterator.next() {
      if case .media = event {
        receivedMedia = true
        break
      }
      worker.events.acknowledgeUnstaged(event)
    }
    XCTAssertTrue(receivedMedia)
    worker.cancel()
    let joined = expectation(description: "dedicated worker joined after delivery cancellation")
    Task {
      await worker.join()
      joined.fulfill()
    }
    await fulfillment(of: [joined], timeout: 2)
  }
}

private func pixelHash(_ sample: CMSampleBuffer) -> UInt64 {
  guard let pixel = CMSampleBufferGetImageBuffer(sample),
    CVPixelBufferLockBaseAddress(pixel, .readOnly) == kCVReturnSuccess
  else { return 0 }
  defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
  var hash: UInt64 = 14_695_981_039_346_656_037
  for plane in 0..<CVPixelBufferGetPlaneCount(pixel) {
    let rows = CVPixelBufferGetHeightOfPlane(pixel, plane)
    let width = CVPixelBufferGetWidth(pixel)
    let stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
    let bytes = CVPixelBufferGetBaseAddressOfPlane(pixel, plane)!.assumingMemoryBound(
      to: UInt8.self)
    for row in 0..<rows {
      for column in 0..<width {
        hash = (hash ^ UInt64(bytes[row * stride + column])) &* 1_099_511_628_211
      }
    }
  }
  return hash
}
