// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import XCTest

@testable import KirinoPlayer

@OutputActor final class PiPVideoRecoveryTests: XCTestCase {
  func testPiPEnqueueBeforeInterruptionNotificationDoesNotFailPlayback() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 3))
    output.setRate(1, at: .init(value: 7, timescale: 1))
    backend.pipRequiresFlush = true
    XCTAssertEqual(
      output.enqueueVideo(
        try SyntheticSamples.video(), output: .pictureInPicture,
        epoch: 3), .backpressure)
    XCTAssertEqual(
      output.enqueueVideo(
        try SyntheticSamples.video(), output: .normal,
        epoch: 3), .accepted)
    XCTAssertEqual(output.enqueueAudio(try SyntheticSamples.audio(), epoch: 3), .accepted)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, .init(value: 7, timescale: 1))
  }

  func testPreparedPausedPiPRecoversOnlyOnForegroundAndRetainsRawStill() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    let generation = await session.generation
    XCTAssertNotNil(backend.pipDisplayedSample)
    await session.setInlinePresentationVisible(false)
    let audio = backend.audioFlushCount
    let normal = backend.physicalFlushCount
    let flushes = backend.pipPhysicalFlushCount
    let clock = backend.currentTime
    let epoch = await session.epoch
    backend.pipRequiresFlush = true
    await session.setInlinePresentationVisible(false)
    XCTAssertEqual(backend.pipPhysicalFlushCount, flushes)
    await session.setInlinePresentationVisible(true)
    XCTAssertFalse(backend.pipRequiresFlush)
    XCTAssertEqual(backend.pipPhysicalFlushCount, flushes + 1)
    XCTAssertNotNil(backend.pipDisplayedSample)
    XCTAssertEqual(backend.audioFlushCount, audio)
    XCTAssertEqual(backend.physicalFlushCount, normal)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.epoch, epoch)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }
  func testInactivePiPSnapshotSkipsTheDisplayedFrameCopy() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    await session.setInlinePresentationVisible(false)
    XCTAssertNotNil(backend.pipDisplayedSample)
    let before = backend.pipObservationCount
    let skipped = await session.pictureInPicturePlaybackSnapshot(observingVideo: false)
    XCTAssertFalse(skipped.observedVideo)
    XCTAssertEqual(backend.pipObservationCount, before)
    _ = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertGreaterThan(backend.pipObservationCount, before)
    await session.stop()
  }
  private func preparedPausedSession() async throws -> (FakeOutput, AppleOutput, PlaybackSession) {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onVideoSample = { backend.displayedSample = $0 }
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    let session = PlaybackSession(
      output: output,
      workerFactory: { FakeMediaWorker(kinds: [.video], sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try ImageSamples.video(), kind: .video,
          trackID: try XCTUnwrap(catalog.tracks.first?.id), nativeEpoch: 0, formatID: 1,
          bytes: 12288, workerGeneration: generation,
          sampleID: .init(serial: 1, decodedFrameSerial: 1, outputIndex: 0)), generation: generation
      ))
    try await session.play()
    try await wait { backend.videoPTS.count == 1 }
    await session.pause()
    let binding = UUID()
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    let surface = await MainActor.run { VideoSurface() }
    try await session.connectPictureInPicture(
      surface.renderer, binding: binding,
      sourceIncarnation: snapshot.sourceIncarnation)
    return (backend, output, session)
  }
  private func connectedOutput() async throws -> (FakeOutput, AppleOutput, UUID) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 3))
    let surface = await MainActor.run { VideoSurface() }
    let binding = UUID()
    inputAssertTrue(await output.attachPictureInPicture(surface.renderer, binding: binding))
    output.setPictureInPictureRecoveryEligible(true, binding: binding)
    return (backend, output, binding)
  }
  func testDuplicateRecoveryFlushesOnlyPiPOnceAndStaleNotificationDoesNotCloseGate() async throws {
    let (backend, output, binding) = try await connectedOutput()
    backend.pipAutoComplete = false
    backend.pipRequiresFlush = true
    let scope = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    let first = Task { await output.recoverPictureInPicture(scope) }
    try await wait { backend.pipIsFlushing }
    let second = Task { await output.recoverPictureInPicture(scope) }
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(output.enqueueVideo(sample, output: .pictureInPicture, epoch: 3), .backpressure)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 3), .accepted)
    let count = backend.pipPhysicalFlushCount
    backend.completePiPFlush()
    inputAssertTrue(await first.value)
    inputAssertTrue(await second.value)
    XCTAssertEqual(backend.pipPhysicalFlushCount, count)
    backend.onEvent?(.pictureInPictureVideoRequiresFlush)
    XCTAssertEqual(output.enqueueVideo(sample, output: .pictureInPicture, epoch: 3), .accepted)
  }
  func testQueuedRecoveryDoesNotFlushAfterForegroundEligibilityIsRevoked() async throws {
    let (backend, output, binding) = try await connectedOutput()
    backend.autoComplete = false
    backend.normalRequiresFlush = true
    let normal = Task { await output.setNormalActivity(.init(activity: .active, routeRevision: 1)) }
    inputAssertTrue(await backend.waitForFlush())
    backend.pipRequiresFlush = true
    let scope = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    var started = false
    let pip = Task {
      started = true
      return await output.recoverPictureInPicture(scope)
    }
    try await wait { started }
    output.setPictureInPictureRecoveryEligible(false, binding: binding)
    let count = backend.pipPhysicalFlushCount
    backend.completeFlush()
    inputAssertTrue(await normal.value)
    inputAssertFalse(await pip.value)
    XCTAssertEqual(backend.pipPhysicalFlushCount, count)
    XCTAssertTrue(backend.pipRequiresFlush)
    output.setPictureInPictureRecoveryEligible(true, binding: binding)
    let current = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    inputAssertTrue(await output.recoverPictureInPicture(current))
    XCTAssertEqual(backend.pipPhysicalFlushCount, count + 1)
  }
  func testOldRecoveryCannotSeedOrOpenReplacementAttachment() async throws {
    let (backend, output, binding) = try await connectedOutput()
    backend.pipAutoComplete = false
    backend.pipRequiresFlush = true
    let old = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    let recovery = Task { await output.recoverPictureInPicture(old) }
    try await wait { backend.pipIsFlushing }
    let replacement = UUID()
    let surface = await MainActor.run { VideoSurface() }
    var replacing = false
    let attach = Task {
      replacing = true
      return await output.attachPictureInPicture(surface.renderer, binding: replacement)
    }
    try await wait { replacing }
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(output.enqueuePictureInPictureRecoverySeed(sample, scope: old), .stale)
    backend.completePiPFlush()
    inputAssertFalse(await recovery.value)
    inputAssertTrue(await attach.value)
    XCTAssertNil(output.pictureInPictureRendererScope(binding: binding))
    output.setPictureInPictureRecoveryEligible(true, binding: replacement)
    let current = try XCTUnwrap(output.pictureInPictureRendererScope(binding: replacement))
    XCTAssertEqual(output.enqueuePictureInPictureRecoverySeed(sample, scope: current), .accepted)
  }
  func testOldRecoveryCannotOpenNewVideoSelection() async throws {
    let (backend, output, binding) = try await connectedOutput()
    backend.pipAutoComplete = false
    backend.pipRequiresFlush = true
    let old = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    let recovery = Task { await output.recoverPictureInPicture(old) }
    try await wait { backend.pipIsFlushing }
    var changing = false
    let selection = Task {
      changing = true
      return await output.flushVideo(keepingClock: true, revision: 4)
    }
    try await wait { changing }
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(output.enqueuePictureInPictureRecoverySeed(sample, scope: old), .stale)
    backend.pipAutoComplete = true
    backend.completePiPFlush()
    inputAssertFalse(await recovery.value)
    inputAssertTrue(await selection.value)
    XCTAssertEqual(
      output.enqueueVideo(sample, output: .pictureInPicture, epoch: 3, revision: 4), .accepted)
  }
  func testPrecedingNormalFlushCannotEraseTheQueuedPiPFlushBarrier() async throws {
    let (backend, output, binding) = try await connectedOutput()
    backend.autoComplete = false
    backend.normalRequiresFlush = true
    let normal = Task { await output.setNormalActivity(.init(activity: .active, routeRevision: 1)) }
    inputAssertTrue(await backend.waitForFlush())
    backend.pipRequiresFlush = true
    backend.pipAutoComplete = false
    let scope = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    var pipStarted = false
    let pip = Task {
      pipStarted = true
      return await output.recoverPictureInPicture(scope)
    }
    try await wait { pipStarted }
    backend.completeFlush()
    inputAssertTrue(await normal.value)
    try await wait { backend.pipIsFlushing }
    var overlapped = false
    backend.onGlobalFlush = {
      if backend.pipIsFlushing {
        overlapped = true
        backend.autoComplete = true
      }
    }
    var epochStarted = false
    let epoch = Task {
      epochStarted = true
      return await output.flush(at: .init(value: 9, timescale: 1), epoch: 5)
    }
    try await wait { epochStarted }
    await Task.yield()
    backend.autoComplete = true
    backend.completePiPFlush()
    inputAssertFalse(await pip.value)
    inputAssertTrue(await epoch.value)
    XCTAssertFalse(overlapped)
    XCTAssertEqual(output.audioEpoch, 5)
    XCTAssertEqual(output.videoEpoch, 5)
  }
  func testFalseFlagPiPFailureIsNotRecoverableAndNormalAudioKeepWorking() async throws {
    let (backend, output, binding) = try await connectedOutput()
    let count = backend.pipPhysicalFlushCount
    backend.pipVideoResult = .failed
    let scope = try XCTUnwrap(output.pictureInPictureRendererScope(binding: binding))
    inputAssertFalse(await output.recoverPictureInPicture(scope))
    XCTAssertEqual(backend.pipPhysicalFlushCount, count)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .pictureInPicture, epoch: 3),
      .failed)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 3), .accepted)
    XCTAssertEqual(output.enqueueAudio(try SyntheticSamples.audio(), epoch: 3), .accepted)
    backend.pipRequiresFlush = true
    inputAssertFalse(await output.recoverPictureInPicture(scope))
    XCTAssertFalse(backend.pipRequiresFlush)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .pictureInPicture, epoch: 3),
      .failed)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 3), .accepted)
  }
  func testPausedRecoveryRetriesTemporaryCapacityWithoutPlaybackAction() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    let generation = await session.generation
    let epoch = await session.epoch
    let audio = backend.audioFlushCount
    let normal = backend.physicalFlushCount
    let videos = backend.pipVideoPTS.count
    let attempts = backend.pipVideoEnqueueAttempts
    let raw = try XCTUnwrap(backend.pipDisplayedSample)
    backend.pipVideoResult = .backpressure
    backend.interruptPiPVideo()
    try await wait { backend.pipVideoEnqueueAttempts > attempts }
    XCTAssertEqual(backend.pipVideoPTS.count, videos)
    backend.pipVideoResult = .accepted
    try await wait { backend.pipVideoPTS.count == videos + 1 }
    XCTAssertTrue(
      CMSampleBufferGetImageBuffer(try XCTUnwrap(backend.pipDisplayedSample))
        === CMSampleBufferGetImageBuffer(raw))
    XCTAssertEqual(backend.audioFlushCount, audio)
    XCTAssertEqual(backend.physicalFlushCount, normal)
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    await session.stop()
  }
  func testSessionStopDuringRecoveryCannotRestoreOldSeed() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    backend.pipAutoComplete = false
    let videos = backend.pipVideoPTS.count
    backend.interruptPiPVideo()
    try await wait { backend.pipIsFlushing }
    let generation = await session.generation
    let stop = Task { await session.stop() }
    try await wait { await session.generation != generation }
    backend.pipAutoComplete = true
    backend.completePiPFlush()
    await stop.value
    XCTAssertEqual(backend.pipVideoPTS.count, videos)
    XCTAssertNil(backend.pipDisplayedSample)
    inputAssertEqual(await session.state, .idle)
  }
  func testActivePausedRecoveryReappliesCurrentCompositedFrameAndCaptionReceipt() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    await session.setPictureInPictureEnabled(true)
    await session.setPictureInPictureActive(true)
    try await wait {
      if case .available = await session.observeDisplayedVideo(output: .pictureInPicture) {
        return true
      }
      return false
    }
    let initialReceipt = await session.captionInformation(output: .pictureInPicture)
    XCTAssertEqual(initialReceipt.identity?.sampleID?.serial, 1)
    XCTAssertGreaterThan(initialReceipt.sequence, 0)
    let before = await session.pictureInPictureUsage()
    let generation = await session.generation
    let epoch = await session.epoch
    let audio = backend.audioFlushCount
    let normal = backend.physicalFlushCount
    let clock = backend.currentTime
    for _ in 0..<3 {
      let flushes = backend.pipPhysicalFlushCount
      backend.interruptPiPVideo()
      try await wait { backend.pipPhysicalFlushCount > flushes && !backend.pipRequiresFlush }
      try await wait {
        if case .available = await session.observeDisplayedVideo(output: .pictureInPicture) {
          return true
        }
        return false
      }
      guard
        case .available(let frame) = await session.observeDisplayedVideo(output: .pictureInPicture)
      else {
        XCTFail("paused PiP did not regain a current composited frame")
        await session.stop()
        return
      }
      let receipt = await session.captionInformation(output: .pictureInPicture)
      XCTAssertEqual(frame.identity.sampleID?.serial, 1)
      XCTAssertEqual(receipt.identity, frame.identity)
      XCTAssertGreaterThan(receipt.sequence, 0)
      let after = await session.pictureInPictureUsage()
      XCTAssertLessThanOrEqual(after.retained, before.retained)
      XCTAssertLessThanOrEqual(after.yuvBytes, before.yuvBytes)
    }
    XCTAssertEqual(backend.audioFlushCount, audio)
    XCTAssertEqual(backend.physicalFlushCount, normal)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.epoch, epoch)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }
  func testResumeCancelsPausedSeedRetryBeforeItCanReplayAnExpiredStill() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    let attempts = backend.pipVideoEnqueueAttempts
    let videos = backend.pipVideoPTS.count
    backend.pipVideoResult = .backpressure
    backend.interruptPiPVideo()
    try await wait { backend.pipVideoEnqueueAttempts > attempts }
    backend.currentTime = .init(value: 5, timescale: 1)
    try await session.play()
    backend.pipVideoResult = .accepted
    try await wait { await session.pictureInPictureUsage().yuvBytes == 0 }
    XCTAssertEqual(backend.pipVideoPTS.count, videos)
    let state = await session.state
    XCTAssertTrue(state == .playing || state == .buffering)
    await session.stop()
  }
  func testLivePausedRecoveryRetainsFrozenAcquisitionIdentityAndCaptionReceipt() async throws {
    try await exerciseLivePausedRecovery(frameLeadsClock: false)
  }
  func testActuallyObservedFrozenFrameMayLeadTheSampledClockDuringRecovery() async throws {
    try await exerciseLivePausedRecovery(frameLeadsClock: true)
  }
  private func exerciseLivePausedRecovery(frameLeadsClock: Bool) async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onVideoSample = { backend.displayedSample = $0 }
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: {
        FakeMediaWorker(
          kinds: [.video], finite: false,
          seekable: false, sourceScopedIdentities: true)
      })
    let catalog = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try ImageSamples.video(), kind: .video,
          trackID: try XCTUnwrap(catalog.tracks.first?.id), nativeEpoch: 0, formatID: 1,
          bytes: 12288, workerGeneration: generation,
          sampleID: .init(serial: 1, decodedFrameSerial: 1, outputIndex: 0)), generation: generation
      ))
    try await session.play()
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    let surface = await MainActor.run { VideoSurface() }
    try await session.connectPictureInPicture(
      surface.renderer, binding: UUID(),
      sourceIncarnation: snapshot.sourceIncarnation)
    await session.setPictureInPictureEnabled(true)
    await session.setPictureInPictureActive(true)
    try await wait {
      if case .available = await session.observeDisplayedVideo(output: .pictureInPicture) {
        return true
      }
      return false
    }
    if frameLeadsClock { backend.currentTime = .init(value: -1, timescale: 1000) }
    await session.pause()
    let frozen = await session.captionInformation(output: .pictureInPicture)
    let currentGeneration = await session.generation
    let epoch = await session.epoch
    XCTAssertNotEqual(currentGeneration, generation)
    let expected = try XCTUnwrap(frozen.identity)
    let audio = backend.audioFlushCount
    let normal = backend.physicalFlushCount
    let clock = backend.currentTime
    let flushes = backend.pipPhysicalFlushCount
    backend.interruptPiPVideo()
    try await wait { backend.pipPhysicalFlushCount > flushes && !backend.pipRequiresFlush }
    try await wait {
      if case .available = await session.observeDisplayedVideo(output: .pictureInPicture) {
        return true
      }
      return false
    }
    if case .available(let restored) = await session.observeDisplayedVideo(
      output: .pictureInPicture)
    {
      XCTAssertEqual(restored.identity, expected)
    } else {
      XCTFail("live frozen PiP image lost on renderer recovery")
    }
    let receipt = await session.captionInformation(output: .pictureInPicture)
    XCTAssertEqual(receipt.identity, expected)
    XCTAssertEqual(backend.audioFlushCount, audio)
    XCTAssertEqual(backend.physicalFlushCount, normal)
    XCTAssertEqual(backend.currentTime, clock)
    XCTAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.generation, currentGeneration)
    inputAssertEqual(await session.epoch, epoch)
    await session.stop()
  }
  func testOrdinaryPreparedFutureRawSeedDoesNotBecomeFrozenProof() async throws {
    let (backend, _, session) = try await preparedPausedSession()
    let videos = backend.pipVideoPTS.count
    let flushes = backend.pipPhysicalFlushCount
    backend.currentTime = .init(value: -1, timescale: 1000)
    backend.interruptPiPVideo()
    try await wait { backend.pipPhysicalFlushCount > flushes && !backend.pipRequiresFlush }
    XCTAssertEqual(backend.pipVideoPTS.count, videos)
    XCTAssertNil(backend.pipDisplayedSample)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }
  private func wait(_ predicate: @OutputActor () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while !(await predicate()), ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await predicate())
  }
}
