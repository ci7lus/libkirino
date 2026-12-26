import AVFoundation
// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest
import os

@testable import KirinoPlayer

@OutputActor final class NormalVideoRecoveryTests: XCTestCase {
  func testEnqueueBeforeNotificationBackpressuresOnlyNormalAndActivationReadsLiveState()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 3))
    let sample = try SyntheticSamples.video()
    output.setRate(1, at: .init(value: 7, timescale: 1))
    backend.normalRequiresFlush = true
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
    XCTAssertEqual(output.enqueueVideo(sample, output: .pictureInPicture, epoch: 3), .accepted)
    XCTAssertEqual(output.enqueueAudio(try SyntheticSamples.audio(), epoch: 3), .accepted)
    inputAssertTrue(await output.setNormalActivity(.init(activity: .active, routeRevision: 0)))
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, .init(value: 7, timescale: 1))
    XCTAssertEqual(output.audioEpoch, 3)
    XCTAssertEqual(output.videoEpoch, 3)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .accepted)
    backend.onEvent?(.normalVideoRequiresFlush)
    backend.onEvent?(.normalVideoRequiresFlush)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .accepted)
    inputAssertTrue(await output.setNormalActivity(.init(activity: .active, routeRevision: 0)))
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
  }

  func testVideoSelectionFlushReopensInterruptedNormalOutput() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 3))
    output.setRate(1, at: .init(value: 7, timescale: 1))
    let audioFlushes = backend.audioFlushCount
    backend.interruptNormalVideo()
    inputAssertTrue(await output.flushVideo(keepingClock: true, revision: 4))
    XCTAssertEqual(backend.normalVideoState, .available)
    // The queued requires-flush notification can now be stale.
    backend.onEvent?(.normalVideoRequiresFlush)
    XCTAssertEqual(
      output.enqueueVideo(
        try SyntheticSamples.video(), output: .normal,
        epoch: 3, revision: 4), .accepted)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, .init(value: 7, timescale: 1))
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(output.videoEpoch, 3)
  }

  func testForegroundActivationBeforeNotificationFlushesLiveInterruption() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setNormalActivity(.init(activity: .inactive, routeRevision: 1)))
    backend.normalRequiresFlush = true
    let flushes = backend.physicalFlushCount
    inputAssertTrue(await output.setNormalActivity(.init(activity: .active, routeRevision: 2)))
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 0), .accepted)
  }

  func testSupersededVideoSelectionFlushCannotReopenNormalOutput() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 3))
    backend.autoComplete = false
    backend.interruptNormalVideo()
    let first = Task { await output.flushVideo(keepingClock: true, revision: 1) }
    inputAssertTrue(await backend.waitForFlush())
    var secondStarted = false
    let second = Task {
      secondStarted = true
      return await output.flushVideo(keepingClock: true, revision: 2)
    }
    try await wait { secondStarted }
    backend.completeFlush()
    inputAssertFalse(await first.value)
    inputAssertTrue(await backend.waitForFlush())
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(
      output.enqueueVideo(sample, output: .normal, epoch: 3, revision: 2), .backpressure)
    backend.completeFlush()
    inputAssertTrue(await second.value)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3, revision: 2), .accepted)
  }

  func testConcurrentNormalRestorationsCoalesce() async throws {
    let backend = FakeOutput()
    let output = AppleOutput(backend: backend)
    backend.normalRequiresFlush = true
    let first = Task { await output.setNormalActivity(.init(activity: .active, routeRevision: 1)) }
    inputAssertTrue(await backend.waitForFlush())
    let second = Task { await output.setNormalActivity(.init(activity: .active, routeRevision: 1)) }
    backend.completeFlush()
    _ = await first.value
    inputAssertTrue(await second.value)
    XCTAssertEqual(backend.physicalFlushCount, 1)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 0), .accepted)
  }

  func testFalseFlagVideoErrorAndAudioErrorRemainFatal() async throws {
    for origin in [PlaybackDiagnosticOrigin.outputVideo, .outputAudio] {
      let backend = FakeOutput()
      let output = AppleOutput(backend: backend)
      output.setRate(1, at: .zero)
      // An audio failure remains fatal even while inline video requires a flush.
      backend.normalRequiresFlush = origin == .outputAudio
      backend.onEvent?(
        .failed(
          code: -11847, origin: origin,
          platformError: .nsError(domain: "AVFoundationErrorDomain", code: -11847)))
      XCTAssertEqual(
        output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 0), .failed)
      XCTAssertEqual(output.enqueueAudio(try SyntheticSamples.audio(), epoch: 0), .failed)
      XCTAssertEqual(backend.rate, 0)
    }
  }
  private func stuckOutput(epoch: UInt64 = 3) async throws -> (
    FakeOutput, AppleOutput, CMSampleBuffer
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: epoch))
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: epoch), .accepted)
    backend.displayedSample = sample
    backend.videoResult = .backpressure
    return (backend, output, sample)
  }

  func testRendererRefusingAfterItsVideoRanOutResumesKeepingPictureAndClock() async throws {
    let (backend, output, sample) = try await stuckOutput()
    output.setRate(1, at: .invalid)
    backend.currentTime = .init(value: 10, timescale: 1)
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
    try await wait { backend.physicalFlushCount == flushes + 1 && !backend.isFlushing }
    backend.videoResult = .accepted
    try await wait { output.enqueueVideo(sample, output: .normal, epoch: 3) == .accepted }
    XCTAssertNotNil(backend.displayedSample)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, .init(value: 10, timescale: 1))
  }

  func testRendererRefusingWhileItStillHoldsVideoIsLeftAlone() async throws {
    let (backend, output, sample) = try await stuckOutput()
    let flushes = backend.physicalFlushCount
    for _ in 0..<5 {
      XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
      await Task.yield()
    }
    XCTAssertEqual(backend.physicalFlushCount, flushes)
  }

  func testDueFrameRecoversAnEmptyPlayingRendererBeforeTheFrameExpires() async throws {
    let (backend, output, first) = try await stuckOutput()
    let clock = CMTime(value: 36, timescale: 1000)
    let due = try SyntheticSamples.video(at: CMSampleBufferGetDuration(first))
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount
    output.setRate(1, at: clock)
    XCTAssertEqual(output.enqueueVideo(due, output: .normal, epoch: 3), .backpressure)
    backend.videoResult = .accepted
    try await wait { output.enqueueVideo(due, output: .normal, epoch: 3) == .accepted }
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertTrue(backend.displayedSample === first)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, clock)

    let next = try SyntheticSamples.video(at: CMTime(value: 2, timescale: 30))
    backend.currentTime = .init(value: 70, timescale: 1000)
    backend.videoResult = .backpressure
    XCTAssertEqual(output.enqueueVideo(next, output: .normal, epoch: 3), .backpressure)
    backend.videoResult = .accepted
    XCTAssertEqual(output.enqueueVideo(next, output: .normal, epoch: 3), .accepted)
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
  }

  func testDueFrameKeepsFutureQueuedVideoAndThePausedPicture() async throws {
    let (backend, output, first) = try await stuckOutput()
    let due = try SyntheticSamples.video(at: CMSampleBufferGetDuration(first))
    let clock = CMTime(value: 36, timescale: 1000)
    backend.currentTime = clock
    let flushes = backend.physicalFlushCount
    XCTAssertEqual(output.enqueueVideo(due, output: .normal, epoch: 3), .backpressure)
    backend.videoResult = .accepted
    let future = try SyntheticSamples.video(at: .init(value: 1, timescale: 1))
    XCTAssertEqual(output.enqueueVideo(future, output: .normal, epoch: 3), .accepted)
    XCTAssertEqual(output.enqueueVideo(first, output: .normal, epoch: 3), .accepted)
    output.setRate(1, at: clock)
    backend.videoResult = .backpressure
    XCTAssertEqual(output.enqueueVideo(due, output: .normal, epoch: 3), .backpressure)
    backend.videoResult = .accepted
    XCTAssertEqual(output.enqueueVideo(due, output: .normal, epoch: 3), .accepted)
    XCTAssertEqual(backend.physicalFlushCount, flushes)
  }

  func testExplicitFlushForgetsThePreviousQueueEvenWithTheSameEpochAndSelection() async throws {
    let (backend, output, first) = try await stuckOutput()
    let clock = CMTime(value: 36, timescale: 1000)
    let due = try SyntheticSamples.video(at: CMSampleBufferGetDuration(first))
    for videoOnly in [true, false] {
      if videoOnly {
        inputAssertTrue(await output.flushVideo(keepingClock: true))
      } else {
        inputAssertTrue(await output.flush(at: .zero, epoch: 3))
      }
      output.setRate(1, at: clock)
      let flushes = backend.physicalFlushCount
      backend.videoResult = .backpressure
      XCTAssertEqual(output.enqueueVideo(due, output: .normal, epoch: 3), .backpressure)
      backend.videoResult = .accepted
      XCTAssertEqual(output.enqueueVideo(first, output: .normal, epoch: 3), .accepted)
      XCTAssertEqual(backend.physicalFlushCount, flushes)
    }
  }

  func testRendererThatStaysStuckIsFlushedOncePerClockInterval() async throws {
    let (backend, output, sample) = try await stuckOutput()
    backend.currentTime = .init(value: 10, timescale: 1)
    let flushes = backend.physicalFlushCount
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
    try await wait { backend.physicalFlushCount == flushes + 1 && !backend.isFlushing }
    for _ in 0..<5 {
      _ = output.enqueueVideo(sample, output: .normal, epoch: 3)
      await Task.yield()
    }
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    backend.currentTime = .init(value: 11, timescale: 1)
    try await wait {
      _ = output.enqueueVideo(sample, output: .normal, epoch: 3)
      return backend.physicalFlushCount == flushes + 2
    }
  }

  func testVideoSuppliedBeforeANewEpochCannotLookStuck() async throws {
    let (backend, output, sample) = try await stuckOutput()
    inputAssertTrue(await output.flush(at: .init(value: 10, timescale: 1), epoch: 4))
    let flushes = backend.physicalFlushCount
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 4), .backpressure)
    await Task.yield()
    XCTAssertEqual(backend.physicalFlushCount, flushes)
  }

  func testRendererDemandingAFlushIsNotTreatedAsStuck() async throws {
    let (backend, output, sample) = try await stuckOutput()
    backend.currentTime = .init(value: 10, timescale: 1)
    backend.normalRequiresFlush = true
    let flushes = backend.physicalFlushCount
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
    await Task.yield()
    XCTAssertEqual(backend.physicalFlushCount, flushes)
  }

  func testFlushThatNeverCompletesFailsTheOutput() async throws {
    let (backend, output, sample) = try await stuckOutput()
    backend.currentTime = .init(value: 10, timescale: 1)
    backend.flushSucceeds = false
    var failed = false
    let listener = Task { @OutputActor in
      for await event in output.events { if case .failed = event { failed = true } }
    }
    defer { listener.cancel() }
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .backpressure)
    try await wait { failed }
  }

  private func wait(_ predicate: @OutputActor () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while !(await predicate()), ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await predicate())
  }
  private func preparedSession() async throws -> (
    FakeOutput, AppleOutput, PlaybackSession, PlaybackCatalog
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onVideoSample = { backend.displayedSample = $0 }
    let output = AppleOutput(backend: backend)
    let session = PlaybackSession(
      output: output,
      workerFactory: { FakeMediaWorker(kinds: [.video], sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    try await feed(session, catalog: catalog, serial: 1)
    try await session.play()
    try await wait { backend.videoPTS.count == 1 }
    return (backend, output, session, catalog)
  }
  private func feed(
    _ session: PlaybackSession, catalog: PlaybackCatalog, serial: UInt64, width: Int = 64
  ) async throws {
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try ImageSamples.video(width: width), kind: .video,
          trackID: try XCTUnwrap(catalog.tracks.first?.id), nativeEpoch: 0, formatID: 1,
          bytes: 12288, workerGeneration: generation,
          sampleID: .init(serial: serial, decodedFrameSerial: serial, outputIndex: 0)),
        generation: generation))
  }
  func testLateInterruptionWhileAlreadyActiveRestoresPausedRawStillOnce() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    await session.setPictureInPicturePrepared(true)
    let generation = await session.generation
    let epoch = await session.epoch
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount
    let videos = backend.videoPTS.count
    let clock = backend.currentTime
    backend.interruptNormalVideo()
    try await wait { backend.videoPTS.count == videos + 1 }
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    inputAssertEqual(await session.presentationInformation().identity?.sampleID?.serial, 1)
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    backend.onEvent?(.normalVideoRequiresFlush)
    backend.onEvent?(.normalVideoRequiresFlush)
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.videoPTS.count, videos + 1)
    inputAssertEqual(await session.epoch, epoch)
    let retained = await session.observation().retainedOutputBytes
    backend.interruptNormalVideo()
    try await wait { backend.videoPTS.count == videos + 2 }
    inputAssertEqual(await session.presentationInformation().identity?.sampleID?.serial, 1)
    inputAssertEqual(await session.observation().retainedOutputBytes, retained)
    XCTAssertEqual(backend.physicalFlushCount, flushes + 2)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    await session.stop()
  }
  func testPausedInterruptionWithoutPreparedPiPRestoresChargedRawStillOnce() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    // A paused still stays current beyond its original display interval.
    backend.currentTime = .init(value: 5, timescale: 1)
    let before = await session.observation()
    let pipBefore = await session.pictureInPictureUsage()
    let raw = try XCTUnwrap(backend.displayedSample)
    let generation = await session.generation
    let epoch = await session.epoch
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount
    let videos = backend.videoPTS.count
    let clock = backend.currentTime
    XCTAssertEqual(pipBefore.retained, 0)
    XCTAssertEqual(backend.pipVideoPTS.count, 0)
    backend.interruptNormalVideo()
    try await wait { backend.videoPTS.count == videos + 1 }
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    let after = await session.observation()
    XCTAssertEqual(after.displayedSampleID?.serial, 1)
    XCTAssertEqual(after.retainedOutputBytes, before.retainedOutputBytes)
    XCTAssertEqual(after.peakRetainedOutputBytes, before.peakRetainedOutputBytes)
    XCTAssertTrue(
      CMSampleBufferGetImageBuffer(try XCTUnwrap(backend.displayedSample))
        === CMSampleBufferGetImageBuffer(raw))
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    let pipAfter = await session.pictureInPictureUsage()
    XCTAssertEqual(pipAfter.retained, 0)
    XCTAssertEqual(pipAfter.running, 0)
    XCTAssertEqual(pipAfter.pending, 0)
    XCTAssertEqual(pipAfter.yuvBytes, 0)
    XCTAssertEqual(backend.pipVideoPTS.count, 0)
    backend.onEvent?(.normalVideoRequiresFlush)
    backend.onEvent?(.normalVideoRequiresFlush)
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.videoPTS.count, videos + 1)
    await session.stop()
  }

  func testPausedReseedRetriesTemporaryBackpressureWithoutPlaybackAction() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let before = await session.observation()
    let generation = await session.generation
    let epoch = await session.epoch
    let audioFlushes = backend.audioFlushCount
    let clock = backend.currentTime
    let attempts = backend.normalVideoEnqueueAttempts
    let videos = backend.videoPTS.count
    let raw = try XCTUnwrap(backend.displayedSample)
    backend.videoResult = .backpressure
    backend.interruptNormalVideo()
    try await wait { backend.normalVideoEnqueueAttempts > attempts }
    XCTAssertEqual(backend.videoPTS.count, videos)
    backend.videoResult = .accepted
    try await wait { backend.videoPTS.count == videos + 1 }
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    let after = await session.observation()
    XCTAssertEqual(after.displayedSampleID, before.displayedSampleID)
    XCTAssertEqual(after.retainedOutputBytes, before.retainedOutputBytes)
    XCTAssertEqual(after.peakRetainedOutputBytes, before.peakRetainedOutputBytes)
    XCTAssertTrue(
      CMSampleBufferGetImageBuffer(try XCTUnwrap(backend.displayedSample))
        === CMSampleBufferGetImageBuffer(raw))
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    await session.stop()
  }

  private func bind(_ session: PlaybackSession) async throws -> (UUID, UInt64) {
    let incarnation = await session.pictureInPicturePlaybackSnapshot().sourceIncarnation
    let binding = UUID()
    let renderer = await MainActor.run {
      VideoRendererHandle(AVSampleBufferDisplayLayer().sampleBufferRenderer)
    }
    try await session.connectPictureInPicture(
      renderer, binding: binding, sourceIncarnation: incarnation)
    return (binding, incarnation)
  }

  func testPausedPiPSeedRetriesTemporaryBackpressureDuringRestoration() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let attempts = backend.normalVideoEnqueueAttempts
    let videos = backend.videoPTS.count
    let generation = await session.generation
    let epoch = await session.epoch
    let audioFlushes = backend.audioFlushCount
    let clock = backend.currentTime
    backend.videoResult = .backpressure
    let restore = Task {
      await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
    }
    try await wait { backend.normalVideoEnqueueAttempts > attempts }
    backend.videoResult = .accepted
    inputAssertTrue(await restore.value)
    XCTAssertEqual(backend.videoPTS.count, videos + 1)
    inputAssertEqual(await session.presentationInformation().identity?.sampleID?.serial, 1)
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testWaitingPictureInPictureIsToldWhenVideoBecomesUnsupported() async throws {
    let (_, _, session, catalog) = try await preparedSession()
    let (binding, _) = try await bind(session)
    let changes = OSAllocatedUnfairLock(initialState: 0)
    let gate = PictureInPictureBindingGate(notify: { _ in changes.withLock { $0 += 1 } })
    inputAssertTrue(await session.setPictureInPictureBindingGate(gate, binding: binding))
    try await feed(session, catalog: catalog, serial: 2)
    let supported = changes.withLock { $0 }
    inputAssertTrue(
      await session.pictureInPicturePlaybackSnapshot(observingVideo: false).failure == nil)

    try await feed(session, catalog: catalog, serial: 3, width: PiPVideoBranch.maximumWidth + 2)
    inputAssertEqual(
      await session.pictureInPicturePlaybackSnapshot(observingVideo: false).failure, .notSupported)
    try await wait { changes.withLock { $0 } > supported }
    try await feed(session, catalog: catalog, serial: 4, width: PiPVideoBranch.maximumWidth + 2)
    try await Task.sleep(for: .milliseconds(50))
    XCTAssertEqual(changes.withLock { $0 }, supported + 1, "an unchanged failure is not news")
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testBlockedRestorationTimesOutWithoutUsingOldHistoryAsSuccess() async throws {
    for active in [false, true] {
      let (backend, _, session, _) = try await preparedSession()
      await session.pause()
      let (binding, incarnation) = try await bind(session)
      if active { await session.setPictureInPictureActive(true) }
      let videos = backend.videoPTS.count
      let attempts = backend.normalVideoEnqueueAttempts
      backend.videoResult = .backpressure
      let deadline = ContinuousClock.now + .milliseconds(60)
      inputAssertFalse(
        await session.restoreInlinePresentation(
          binding: binding,
          sourceIncarnation: incarnation, deadline: deadline))
      XCTAssertGreaterThan(backend.normalVideoEnqueueAttempts, attempts)
      XCTAssertLessThan(ContinuousClock.now, deadline + .seconds(1))
      XCTAssertEqual(backend.videoPTS.count, videos)
      inputAssertEqual(await session.outputActivity().activity, active ? .suspended : .active)
      backend.videoResult = .accepted
      await session.disconnectPictureInPicture(binding: binding)
      await session.stop()
    }
  }

  func testWaitingReseedRejectsStopSourceRouteSelectionAndBindingChanges() async throws {
    for change in 0..<5 {
      let (backend, _, session, _) = try await preparedSession()
      await session.pause()
      let (binding, incarnation) = try await bind(session)
      let gate = PictureInPictureBindingGate(notify: { _ in })
      inputAssertTrue(await session.setPictureInPictureBindingGate(gate, binding: binding))
      await session.setPictureInPictureActive(true)
      let attempts = backend.normalVideoEnqueueAttempts
      let videos = backend.videoPTS.count
      backend.videoResult = .backpressure
      let restore = Task {
        await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
      }
      try await wait { backend.normalVideoEnqueueAttempts > attempts }
      switch change {
      case 0: await session.stop()
      case 1:
        _ = try await session.prepare(
          PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement"))))
      case 2: await session.setInlinePresentationVisible(false)
      case 3: try await session.selectVideo(.disabled)
      default: gate.invalidate(.invalidated)
      }
      backend.videoResult = .accepted
      inputAssertFalse(await restore.value)
      XCTAssertEqual(backend.videoPTS.count, videos)
      await session.disconnectPictureInPicture(binding: binding)
      await session.stop()
    }
  }

  func testCancelledRestorationReleasesItsWaitAndRollsBackActivity() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let attempts = backend.normalVideoEnqueueAttempts
    let videos = backend.videoPTS.count
    backend.videoResult = .backpressure
    let restore = Task {
      await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
    }
    try await wait { backend.normalVideoEnqueueAttempts > attempts }
    restore.cancel()
    inputAssertFalse(await restore.value)
    inputAssertEqual(await session.outputActivity().activity, .suspended)
    XCTAssertEqual(backend.videoPTS.count, videos)
    backend.videoResult = .accepted
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testNativeDeadlineFailureRollsBackBlockedInlineRestoration() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let videos = backend.videoPTS.count
    backend.videoResult = .backpressure
    let results = await Task { @MainActor in
      var results: [Bool] = []
      let completion = PictureInPictureCompletion(timeout: .milliseconds(60)) { results.append($0) }
      await PictureInPictureRestoreBarrier.complete(
        completion, isCurrent: { true },
        restore: { true },
        resumeInline: {
          await session.restoreInlinePresentation(
            binding: binding,
            sourceIncarnation: incarnation, deadline: completion.deadline)
        })
      completion.finish(true)
      return results
    }.value
    XCTAssertEqual(results, [false])
    inputAssertEqual(await session.outputActivity().activity, .suspended)
    XCTAssertEqual(backend.videoPTS.count, videos)
    backend.videoResult = .accepted
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testDeadlineOrCancellationSuspendsInlineBeforeHeldFlushCompletes() async throws {
    for cancelled in [false, true] {
      let (backend, output, session, _) = try await preparedSession()
      await session.pause()
      let (binding, incarnation) = try await bind(session)
      await session.setPictureInPictureActive(true)
      let generation = await session.generation
      let epoch = await session.epoch
      let videos = backend.videoPTS.count
      let audioFlushes = backend.audioFlushCount
      let clock = backend.currentTime
      backend.normalRequiresFlush = true
      backend.autoComplete = false
      let restore = Task {
        await session.restoreInlinePresentation(
          binding: binding, sourceIncarnation: incarnation,
          deadline: .now + (cancelled ? .seconds(10) : .milliseconds(60)))
      }
      inputAssertTrue(await backend.waitForFlush())
      if cancelled { restore.cancel() }
      try await wait { await session.outputActivity().activity == .suspended }
      XCTAssertTrue(backend.isFlushing)
      XCTAssertEqual(backend.videoPTS.count, videos)
      inputAssertEqual(await session.generation, generation)
      inputAssertEqual(await session.epoch, epoch)
      XCTAssertEqual(backend.audioFlushCount, audioFlushes)
      XCTAssertEqual(backend.currentTime, clock)
      XCTAssertEqual(backend.rate, 0)
      backend.autoComplete = true
      backend.completeFlush()
      inputAssertFalse(await restore.value)
      inputAssertEqual(await session.outputActivity().activity, .suspended)
      XCTAssertEqual(
        output.enqueueVideo(
          try SyntheticSamples.video(), output: .normal,
          epoch: epoch), .backpressure)
      XCTAssertEqual(backend.videoPTS.count, videos)
      await session.disconnectPictureInPicture(binding: binding)
      await session.stop()
    }
  }

  func testCancelledOldHeldFlushRestoreCannotRevokeNewerOperation() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let videos = backend.videoPTS.count
    backend.normalRequiresFlush = true
    backend.autoComplete = false
    let first = Task {
      await session.restoreInlinePresentation(
        binding: binding, sourceIncarnation: incarnation,
        deadline: .now + .seconds(5))
    }
    inputAssertTrue(await backend.waitForFlush())
    var secondClockReads = 0
    backend.onCurrentTime = { secondClockReads += 1 }
    let second = Task {
      await session.restoreInlinePresentation(
        binding: binding, sourceIncarnation: incarnation,
        deadline: .now + .seconds(5))
    }
    // The first operation is held inside the native flush. A clock read proves
    // the second operation owns restoration and has reached its seed attempt.
    try await wait { secondClockReads > 0 }
    first.cancel()
    backend.autoComplete = true
    backend.completeFlush()
    inputAssertFalse(await first.value)
    inputAssertTrue(await second.value)
    inputAssertEqual(await session.outputActivity().activity, .active)
    XCTAssertEqual(backend.videoPTS.count, videos + 1)
    backend.onCurrentTime = nil
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testSupersededRestoreCannotRollBackNewerWaitingOperation() async throws {
    let (backend, _, session, _) = try await preparedSession()
    await session.pause()
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let attempts = backend.normalVideoEnqueueAttempts
    let videos = backend.videoPTS.count
    backend.videoResult = .backpressure
    let first = Task {
      await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
    }
    try await wait { backend.normalVideoEnqueueAttempts > attempts }
    let second = Task {
      await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
    }
    try await wait { backend.normalVideoEnqueueAttempts > attempts + 1 }
    inputAssertFalse(await first.value)
    inputAssertEqual(await session.outputActivity().activity, .active)
    backend.videoResult = .accepted
    inputAssertTrue(await second.value)
    XCTAssertEqual(backend.videoPTS.count, videos + 1)
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testPlayingReseedDoesNotRetryAfterClockLeavesFrameInterval() async throws {
    let (backend, _, session, _) = try await preparedSession()
    backend.currentTime = .init(value: 1, timescale: 60)
    let (binding, incarnation) = try await bind(session)
    await session.setPictureInPictureActive(true)
    let attempts = backend.normalVideoEnqueueAttempts
    let videos = backend.videoPTS.count
    backend.videoResult = .backpressure
    let restore = Task {
      await session.restoreInlinePresentation(binding: binding, sourceIncarnation: incarnation)
    }
    try await wait { backend.normalVideoEnqueueAttempts > attempts }
    backend.currentTime = .init(value: 5, timescale: 1)
    backend.videoResult = .accepted
    inputAssertFalse(await restore.value)
    XCTAssertEqual(backend.videoPTS.count, videos)
    await session.disconnectPictureInPicture(binding: binding)
    await session.stop()
  }

  func testPlayingRecoveryWithoutPiPRestoresOnlyCurrentClockInterval() async throws {
    for current in [true, false] {
      let (backend, _, session, _) = try await preparedSession()
      backend.currentTime = current ? .init(value: 1, timescale: 60) : .init(value: 5, timescale: 1)
      let videos = backend.videoPTS.count
      let events = await session.outputEventCount
      backend.autoComplete = false
      backend.interruptNormalVideo()
      inputAssertTrue(await backend.waitForFlush())
      // The monitor consumes this second event after the first restoration completes.
      backend.onEvent?(.normalVideoRequiresFlush)
      backend.autoComplete = true
      backend.completeFlush()
      try await wait { await session.outputEventCount >= events + 2 }
      XCTAssertEqual(backend.videoPTS.count, videos + (current ? 1 : 0))
      if current {
        inputAssertEqual(await session.state, .playing)
        XCTAssertEqual(backend.rate, 1)
      }
      let usage = await session.pictureInPictureUsage()
      XCTAssertEqual(usage.retained, 0)
      XCTAssertEqual(backend.pipVideoPTS.count, 0)
      await session.stop()
    }
  }

  func testStopOrSourceReplacementDuringNormalFlushCannotReseedOldFrame() async throws {
    for (stop, prepared) in [(true, true), (true, false), (false, true), (false, false)] {
      let (backend, _, session, _) = try await preparedSession()
      await session.pause()
      if prepared { await session.setPictureInPicturePrepared(true) }
      let generation = await session.generation
      let videos = backend.videoPTS.count
      backend.autoComplete = false
      backend.interruptNormalVideo()
      inputAssertTrue(await backend.waitForFlush())
      let replacement = Task { () throws -> PlaybackCatalog? in
        if stop {
          await session.stop()
          return nil
        }
        return try await session.prepare(
          PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement"))))
      }
      try await wait { await session.generation != generation }
      backend.autoComplete = true
      backend.completeFlush()
      let catalog = try await replacement.value
      XCTAssertEqual(
        backend.videoPTS.count, videos, "A superseded recovery must not restore the old raw still")
      let next =
        if let catalog { catalog } else {
          try await session.prepare(
            PlaybackSourceContext(.file(URL(fileURLWithPath: "/after-stop"))))
        }
      try await feed(session, catalog: next, serial: 2)
      try await session.play()
      try await wait { backend.videoPTS.count == videos + 1 }
      inputAssertEqual(await session.state, .playing)
      inputAssertEqual(await session.presentationInformation().identity?.sampleID?.serial, 2)
      await session.stop()
    }
  }

  func testHiddenRouteDuringNormalFlushCannotReopenOrReseed() async throws {
    for prepared in [false, true] {
      let (backend, output, session, _) = try await preparedSession()
      await session.pause()
      if prepared { await session.setPictureInPicturePrepared(true) }
      let videos = backend.videoPTS.count
      backend.autoComplete = false
      backend.interruptNormalVideo()
      inputAssertTrue(await backend.waitForFlush())
      let hidden = Task { await session.setInlinePresentationVisible(false) }
      try await wait { await session.outputActivity().activity == .inactive }
      backend.autoComplete = true
      backend.completeFlush()
      await hidden.value
      XCTAssertEqual(backend.videoPTS.count, videos)
      inputAssertEqual(await session.state, .paused)
      let epoch = await session.epoch
      XCTAssertEqual(
        output.enqueueVideo(
          try SyntheticSamples.video(), output: .normal,
          epoch: epoch), .backpressure)
      await session.stop()
    }
  }

}
