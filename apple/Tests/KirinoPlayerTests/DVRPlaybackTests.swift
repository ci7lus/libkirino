import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRPlaybackTests: XCTestCase, @unchecked Sendable {
  func testMainAudioSurvivesDVREntryAndBackwardSeekFromLaterClock() async throws {
    try await checkRetainedAudioSelection(.main)
  }

  func testSubAudioSurvivesDVREntryAndBackwardSeekFromLaterClock() async throws {
    try await checkRetainedAudioSelection(.sub)
  }

  private func checkRetainedAudioSelection(_ selection: DualMonoSelection) async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.selectAudio(.automatic, dualMono: selection)
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let begin = try XCTUnwrap(snapshot.ranges.first?.begin)
    let targets = try [36000, 18000].map { offset in
      try snapshot.position(
        in: 0, at: .init(value: begin.time.value + Int64(offset), timescale: 90000))
    }
    for (index, target) in targets.enumerated() {
      let before = await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        backend.currentTime = CMTime(value: target.time.value + 900000, timescale: 90000)
        let measurement = DVRSeekSampleBoundary(
          audio: backend.audioPTS.count, video: backend.videoPTS.count)
        backend.onGlobalFlush = { [weak backend] in
          guard let backend else { return }
          measurement.audio = backend.audioPTS.count
          measurement.video = backend.videoPTS.count
        }
        return measurement
      }
      let playing = Task {
        if index == 0 { return try await h.session.playDVR(h.dvr, at: target) }
        return try await h.session.seekDVR(to: target)
      }
      let timeout = Task {
        try await Task.sleep(for: .seconds(3))
        playing.cancel()
      }
      let result: DVRSeekResult
      do {
        result = try await playing.value
      } catch {
        timeout.cancel()
        let audioCount = await OutputActor.run {
          (h.output.backend as! FakeOutput).audioPTS.count - before.audio
        }
        XCTAssertGreaterThan(
          audioCount, 0, "retained \(selection) must produce audio after DVR rewind")
        XCTFail("DVR playback with retained \(selection) must land near its target: \(error)")
        return
      }
      timeout.cancel()
      XCTAssertEqual(result.requested, target)
      XCTAssertGreaterThanOrEqual(result.actual.time.value, target.time.value)
      XCTAssertLessThan(result.actual.time.value - target.time.value, 9000)
      let deadline = ContinuousClock.now + .seconds(3)
      while await OutputActor.run({ (h.output.backend as! FakeOutput).audioPTS.count })
        <= before.audio,
        ContinuousClock.now < deadline
      { await Task.yield() }
      let accepted = await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        return (
          audio: Array(backend.audioPTS.dropFirst(before.audio)),
          video: Array(backend.videoPTS.dropFirst(before.video))
        )
      }
      XCTAssertFalse(
        accepted.audio.isEmpty, "retained \(selection) must produce audio after DVR rewind")
      XCTAssertFalse(accepted.video.isEmpty)
      let firstAudio = try XCTUnwrap(accepted.audio.first)
      XCTAssertLessThan(abs(firstAudio.seconds - Double(target.time.value) / 90000), 0.1)
      inputAssertEqual(await h.session.audioSelectionSnapshot.dualMono, selection)
    }
  }

  func testMainAudioSurvivesSealedReturnWithResetPTS() async throws {
    try await checkSealedReturnAudio(.main)
  }
  func testSubAudioSurvivesSealedReturnWithResetPTS() async throws {
    try await checkSealedReturnAudio(.sub)
  }
  func testRetainedAudioSurvivesSealedReturnWithContinuingPTS() async throws {
    for selection in [DualMonoSelection.main, .sub] {
      try await checkSealedReturnAudio(selection, timestampOffset: 20 * 90000)
    }
  }
  func testSealedReturnAudioCheckpointSurvivesLaterClockAdvance() async throws {
    try await checkSealedReturnAudio(
      .main, timestampOffset: 20 * 90000, advanceClockAfterProgress: true)
  }
  private func checkSealedReturnAudio(
    _ selection: DualMonoSelection, timestampOffset: UInt64? = nil,
    advanceClockAfterProgress: Bool = false
  ) async throws {
    let h = try await DVRPlaybackHarness(
      futureBytes: 0, fixture: "mpeg2-mono", reconnectTimestampOffset: timestampOffset)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.selectAudio(.automatic, dualMono: selection)
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    XCTAssertEqual(snapshot.window, .sealed)
    let old = try XCTUnwrap(snapshot.ranges.first?.begin)
    let before = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.currentTime = CMTimeAdd(backend.currentTime, CMTime(value: 12, timescale: 1))
      return (audio: backend.audioPTS.count, video: backend.videoPTS.count)
    }
    let oldSource = await h.session.inputCapabilities?.sourceID
    let oldRevision = await h.input.statistics().connectionRevision
    let returning = Task { try await h.session.returnToLive() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: timestampOffset ?? 0))
    let result = try await returning.value
    XCTAssertEqual(result.reason, .jumped)
    let resumed = await h.session.observation()
    let deadline = ContinuousClock.now + .seconds(3)
    var observation = resumed
    while ContinuousClock.now < deadline {
      let counts = await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        return (backend.audioPTS.count, backend.videoPTS.count)
      }
      observation = await h.session.observation()
      if counts.0 > before.audio + 1 && counts.1 > before.video + 1,
        observation.audioSamples > resumed.audioSamples, observation.audioCoversClock
      {
        break
      }
      try await Task.sleep(for: .milliseconds(5))
    }
    let presentation = await h.session.presentationInformation()
    // Produced-media counters are coalesced, so they can trail accepted output.
    let counted = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < counted,
      await h.session.observation().nativeProducedAudioBuffers <= resumed.nativeProducedAudioBuffers
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    let produced = await h.session.observation().nativeProducedAudioBuffers
    let accepted = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      return (
        Array(backend.audioPTS.dropFirst(before.audio)),
        Array(backend.videoPTS.dropFirst(before.video))
      )
    }
    if advanceClockAfterProgress {
      await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        backend.currentTime = CMTimeAdd(backend.currentTime, CMTime(value: 3600, timescale: 1))
      }
      let later = await h.session.observation()
      XCTAssertFalse(later.audioCoversClock)
      XCTAssertNotEqual(later.position, observation.position)
    }
    XCTAssertGreaterThan(produced, resumed.nativeProducedAudioBuffers)
    XCTAssertGreaterThan(observation.audioSamples, resumed.audioSamples)
    print(
      "sealed return \(selection), offset \(timestampOffset ?? 0), native audio \(resumed.nativeProducedAudioBuffers) -> \(observation.nativeProducedAudioBuffers), accepted samples \(resumed.audioSamples) -> \(observation.audioSamples)"
    )
    XCTAssertGreaterThan(
      accepted.0.count, 1,
      "retained \(selection) must generate and accept audio after fresh reception")
    XCTAssertGreaterThan(accepted.1.count, 1)
    if let first = accepted.0.first, let last = accepted.0.last {
      XCTAssertGreaterThan(last.seconds, first.seconds)
    }
    if let first = accepted.1.first, let last = accepted.1.last {
      XCTAssertGreaterThan(last.seconds, first.seconds)
    }
    XCTAssertTrue(observation.audioCoversClock)
    if let first = accepted.0.first, let firstVideo = accepted.1.first {
      XCTAssertGreaterThanOrEqual(first.seconds, Double(timestampOffset ?? 0) / 90000)
      XCTAssertGreaterThanOrEqual(firstVideo.seconds, Double(timestampOffset ?? 0) / 90000)
    }
    let selected = await h.session.audioSelectionSnapshot
    XCTAssertEqual(selected.availability, .available)
    XCTAssertEqual(selected.dualMono, selection)
    let newSource = await h.session.inputCapabilities?.sourceID
    XCTAssertNotEqual(newSource, oldSource)
    XCTAssertEqual(selected.appliedTrack?.sourceID, newSource)
    inputAssertEqual(await h.input.statistics().connectionRevision, oldRevision + 1)
    XCTAssertEqual(h.server.requests.count, 2)
    inputAssertEqual(presentation.identity?.scope.generation, await h.session.generation)
    do {
      _ = try await h.session.playDVR(h.dvr, at: old)
      XCTFail("retired DVR token admitted")
    } catch PlaybackFailure.dvr(let failure) {
      guard case .native(_, .some(let reason)) = failure.context.cause else {
        return XCTFail("DVR rejection reason missing")
      }
      XCTAssertEqual(reason.rawValue, KIRINO_DVR_STALE_IDENTITY.rawValue)
    }
  }

  func testLimitDiagnosticsIncludeDVRResourceLimit() {
    XCTAssertEqual(PlaybackFailure.limit.diagnostic.code, Int32(KIRINO_LIMIT.rawValue))
    XCTAssertEqual(PlaybackFailure.limit.diagnostic.cause, .unnamedLimit)
    for (native, limited) in [
      (KIRINO_LIMIT, true), (KIRINO_NO_MEMORY, false), (KIRINO_CANCELLED, false),
      (KIRINO_UNSUPPORTED, false),
    ] {
      let context = DVRFailureContext(
        operation: .entry, stage: .entryPrepare,
        cause: .native(status: Int32(native.rawValue), reason: nil))
      let diagnostic = PlaybackFailure.dvr(DVRFailure(context: context)).diagnostic
      XCTAssertEqual(diagnostic.code, Int32(native.rawValue))
      XCTAssertEqual(diagnostic.cause, limited ? .unnamedLimit : nil)
      XCTAssertEqual(diagnostic.dvrContext, context)
    }
    XCTAssertNil(PlaybackFailure.unsupported.diagnostic.cause)
    XCTAssertNil(PlaybackFailure.failed(code: Int32(KIRINO_LIMIT.rawValue)).diagnostic.cause)
  }

  func testPlayDVRReturnsRequestedAndActuallyPresentedPosition() async throws {
    try await checkFile("avc-stereo")
  }
  func testAudioOnlyAndVideoOnlyDVRReportFirstPresentationTime() async throws {
    try await checkFile("p3-audio-only")
    try await checkFile("p3-video-only")
  }
  func testInterlacedDVRReportsPresentedFieldTime() async throws {
    try await checkFile("p3-interlaced")
  }
  func testCaptionPlanesAndBMLTransportReplayFromDVR() async throws {
    try await checkFile("group2-captions")
  }
  private func checkFile(_ filename: String) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/\(filename).ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 128 * 1024 * 1024, dvrIngressBytes: 4 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count + 188,
          futureBufferBytes: 188 * 128), resourceLimits: limits))
    try await dvr.start(input)
    var snapshot = try await dvr.snapshot()
    let deadline = ContinuousClock.now + .seconds(3)
    while snapshot.retainedEnd < UInt64(data.count / 4096 * 4096 - 188),
      ContinuousClock.now < deadline
    {
      await Task.yield()
      snapshot = try await dvr.snapshot()
    }
    snapshot = try await dvr.finish()
    let rangeIndex = filename == "group2-captions" ? snapshot.ranges.count - 1 : 0
    let range = try XCTUnwrap(
      snapshot.ranges.indices.contains(rangeIndex) ? snapshot.ranges[rangeIndex] : nil)
    let offset = min(Int64(36000), max(1, (range.end.time.value - range.begin.time.value) / 2))
    let requested = try snapshot.position(
      in: rangeIndex,
      at: PlaybackTime(
        value: range.begin.time.value + offset,
        timescale: 90000, epoch: range.begin.time.epoch))
    let firstPresentation = DVRFirstPresentation()
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        backend?.displayedSample = sample
        backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
        firstPresentation.observe(sample)
      }
      if filename == "p3-audio-only" {
        backend.onAudioSample = { [weak backend] sample in
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
          firstPresentation.observe(sample)
        }
      }
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let result = try await session.playDVR(dvr, at: requested)
    XCTAssertEqual(result.requested, requested)
    XCTAssertEqual(result.actual.sourceID, requested.sourceID)
    XCTAssertLessThanOrEqual(result.accessPoint.time.value, requested.time.value)
    let expected = try XCTUnwrap(firstPresentation.time)
    let ticks = CMTimeConvertScale(expected, timescale: 90000, method: .roundHalfAwayFromZero)
    XCTAssertEqual(result.actual.time.value, ticks.value, filename)

    inputAssertEqual(await session.epoch, result.presentationEpoch)
    let presented = await session.presentationInformation()
    XCTAssertNotNil(presented.identity)
    await session.stop()
  }
  func testEnterDVRAnchorsPresentedPESAndFreezesPlayback() async throws {
    let h = try await DVRPlaybackHarness()
    defer { h.server.stop() }
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let proof = try await h.session.presentedDVRSourcePosition()
    let before = try await h.dvr.resolvePresentedPosition(proof)
    let snapshot = try await h.session.enterDVR(h.dvr)
    inputAssertEqual(await h.session.state, .paused)
    let frozen = await h.session.presentationInformation()
    XCTAssertTrue(frozen.frozen)
    XCTAssertNotNil(frozen.identity)
    XCTAssertGreaterThan(snapshot.retainedEnd, before.native.ts.pes_offset)
    XCTAssertTrue(snapshot.window == .active || snapshot.window == .sealed)
    let result = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    XCTAssertEqual(result.actual.sourceID, before.sourceID)
    await h.session.stop()
    _ = await h.dvr.cancel()
  }

  func testPauseDVRThenPlayAttachesCurrentLiveEdgeWithoutAnotherHTTP() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    await h.session.pause()
    let revision = await h.input.statistics().connectionRevision
    let oldEpoch = await h.session.epoch
    let playing = Task { try await h.session.play() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(h.data)
    try await playing.value
    XCTAssertEqual(h.server.requests.count, 1)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    inputAssertTrue(await h.session.epoch > oldEpoch)
    inputAssertEqual(await h.session.state, .playing)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
  }
  func testImmediateLiveReturnResumesPausedLiveWithoutDVRReader() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    await h.session.pause()
    let revision = await h.input.statistics().connectionRevision
    let returning = Task { try await h.session.returnToLive() }
    let deadline = ContinuousClock.now + .seconds(1)
    while await h.input.statistics().reservedBytes < 72 * 1024 * 1024,
      ContinuousClock.now < deadline
    { await Task.yield() }
    h.server.sendLive(h.data)
    let result = try await returning.value
    XCTAssertEqual(result.reason, .jumped)
    inputAssertEqual(await h.session.state, .playing)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    XCTAssertEqual(h.server.requests.count, 1)
  }

  func testLiveReaderThatFellBehindRejoinsLiveWithoutFailing() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let revision = await h.input.statistics().connectionRevision
    var sawReconnect = false
    await h.input.stopLivePlaybackForTesting()
    let deadline = ContinuousClock.now + .seconds(5)
    while ContinuousClock.now < deadline {
      let state = await h.session.state
      XCTAssertNotEqual(state, .failed)
      if state == .paused || state == .preparing { sawReconnect = true }
      if sawReconnect, await h.input.statistics().subscriberQueueBytes > 0 || state == .playing {
        break
      }
      if sawReconnect { h.server.sendLive(h.data) }
      try await Task.sleep(for: .milliseconds(20))
    }
    XCTAssertTrue(sawReconnect, "the reader must be restarted")
    h.server.sendLive(h.data)
    let playing = ContinuousClock.now + .seconds(5)
    while await h.session.state != .playing, ContinuousClock.now < playing { await Task.yield() }
    inputAssertEqual(await h.session.state, .playing)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    XCTAssertEqual(h.server.requests.count, 1)
  }

  func testSealedExitClearsTokensAndStartsFreshReception() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    XCTAssertEqual(snapshot.window, .sealed)
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
    let old = try XCTUnwrap(snapshot.ranges.first?.begin)
    let revision = await h.input.statistics().connectionRevision
    let returning = Task { try await h.session.returnToLive() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 20 * 90000))
    _ = try await returning.value
    XCTAssertEqual(h.server.requests.count, 2)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision + 1)
    do {
      _ = try await h.session.playDVR(h.dvr, at: old)
      XCTFail("old generation admitted")
    } catch PlaybackFailure.dvr(let failure) {
      guard case .native(_, .some(let reason)) = failure.context.cause else {
        return XCTFail("DVR rejection reason missing")
      }
      XCTAssertEqual(reason.rawValue, KIRINO_DVR_STALE_IDENTITY.rawValue)
    }
  }
  func testSealedExitWithRecordingRejoinsSameReceiver() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer {
      if FileManager.default.fileExists(atPath: path.path) {
        try? FileManager.default.removeItem(at: path)
      }
    }
    let job = try await h.dvr.record(from: .liveEdge, to: path)
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    XCTAssertEqual(snapshot.window, .sealed)
    let revision = await h.input.statistics().connectionRevision
    let returning = Task { try await h.session.returnToLive() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(h.data)
    _ = try await returning.value
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    XCTAssertEqual(h.server.requests.count, 1)
    try await job.finish()
    let result = await job.result()
    XCTAssertEqual(result.end, .finished)
    let saved = try Data(contentsOf: path)
    let range = try result.savedRange(at: 0)
    let input = h.data + h.data
    XCTAssertEqual(
      saved,
      input.subdata(
        in: Int(range.beginOffset)..<Int(range.beginOffset + result.completePacketBytes)))
    XCTAssertGreaterThan(result.completePacketBytes, 0)
  }

  func testImmediateLiveReturnAfterDVRReaderHitsTimelineBoundary() async throws {
    let h = try await DVRPlaybackHarness(reconnectTimestampOffset: 1_800_000)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let start = try XCTUnwrap(snapshot.ranges.first?.begin)
    _ = try await h.session.playDVR(h.dvr, at: start)

    h.server.sendLive(Data(repeating: 0, count: 188) + dvrShiftedTimestamps(h.data, ticks: 900000))
    let deadline = ContinuousClock.now + .seconds(5)
    while await h.session.state != .failed, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    let report = await h.session.failureReport
    guard case .dvr(let failure) = report?.failure else {
      return XCTFail("Missing DVR reader failure: \(String(describing: report?.failure))")
    }
    XCTAssertEqual(failure.context.operation, .reader)
    XCTAssertEqual(failure.context.stage, .readerRead)
    XCTAssertEqual(
      failure.context.cause,
      .native(
        status: Int32(KIRINO_SOURCE_CHANGED.rawValue),
        reason: DVRReason(KIRINO_DVR_TIMELINE_BOUNDARY)))

    let returning = Task { try await h.session.returnToLive(mode: .immediate) }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 1_800_000))
    let result = try await returning.value
    XCTAssertEqual(result.reason, .jumped)
    await waitForPresentation(h.session)
    let resumed = await h.session.observation()
    var observation = resumed
    let outputDeadline = ContinuousClock.now + .seconds(3)
    while observation.audioSamples == 0 || !observation.audioCoversClock
      || observation.displayedWorkerGeneration != resumed.generation
    {
      if ContinuousClock.now >= outputDeadline { break }
      try await Task.sleep(for: .milliseconds(5))
      observation = await h.session.observation()
    }
    XCTAssertEqual(observation.displayedWorkerGeneration, resumed.generation)
    XCTAssertGreaterThan(observation.videoFrames, 0)
    XCTAssertGreaterThan(observation.audioSamples, 0)
    XCTAssertTrue(observation.audioCoversClock)
  }

  func testReturnFailurePreservesFrozenFrameWithoutResumingDVR() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    _ = try await h.session.enterDVR(h.dvr)
    let before = await h.session.presentationInformation()
    h.server.stop()
    do {
      try await h.session.returnToLive()
      XCTFail("closed server accepted")
    } catch {}
    let after = await h.session.presentationInformation()
    XCTAssertTrue(after.frozen)
    XCTAssertEqual(after.identity, before.identity)
    inputAssertEqual(await h.session.state, .failed)
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
  }
  func testStopCancelsDelayedLiveReturnWithoutLateSourceCommit() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    _ = try await h.session.enterDVR(h.dvr)
    await h.headerGate.blockNext()
    let returning = Task { try await h.session.returnToLive() }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.headerGate.calls < 2, ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await h.headerGate.calls, 2)
    let stopping = Task { await h.session.stop() }
    while await h.input.statistics().activeHTTPRequests != 0, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
    await h.headerGate.release()
    await stopping.value
    do {
      _ = try await returning.value
      XCTFail("late live return committed")
    } catch {}
    inputAssertEqual(await h.session.state, .idle)
    XCTAssertEqual(h.server.requests.count, 1)
  }

  func testDVRSeekWaitsForPresentationAfterOutputEpochChanges() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let target = try XCTUnwrap(snapshot.ranges.first?.begin)
    let submitted = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = nil
      return backend.videoPTS.count
    }
    let seeking = Task { try await h.session.seekDVR(to: target) }
    defer { seeking.cancel() }
    let deadline = ContinuousClock.now + .seconds(3)
    while await OutputActor.run({ (h.output.backend as! FakeOutput).videoPTS.count }) == submitted,
      ContinuousClock.now < deadline
    { try await Task.sleep(for: .milliseconds(5)) }
    let epochBeforeFlush = await h.session.epoch
    let seekGeneration = await h.session.generation
    let firstAfterFlush = DVRFirstPresentation()
    await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      XCTAssertGreaterThan(backend.videoPTS.count, submitted)
      backend.onGlobalFlush = { [weak backend] in
        backend?.onVideoSample = { [weak backend] sample in
          guard firstAfterFlush.time == nil else { return }
          backend?.displayedSample = sample
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
          firstAfterFlush.observe(sample)
        }
      }
      backend.onEvent?(.automaticFlush(at: backend.currentTime))
    }
    let result = try await seeking.value
    let displayed = await h.session.presentationInformation()
    XCTAssertGreaterThan(result.presentationEpoch, epochBeforeFlush)
    XCTAssertEqual(displayed.identity?.scope.generation, seekGeneration)
    XCTAssertEqual(displayed.identity?.scope.epoch, result.presentationEpoch)
    XCTAssertEqual(result.actual.sourceID, target.sourceID)
    XCTAssertEqual(result.actual.time.epoch, target.time.epoch)
    let firstPTS = try XCTUnwrap(firstAfterFlush.time)
    XCTAssertEqual(
      CMTimeConvertScale(
        firstPTS, timescale: result.actual.time.timescale,
        method: .roundHalfAwayFromZero
      ).value, result.actual.time.value)
  }

  func testRapidDVRSeeksCannotCommitAnOlderPresentation() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let begin = try XCTUnwrap(snapshot.ranges.first?.begin)
    let firstPosition = try snapshot.position(
      in: 0, at: .init(value: begin.time.value + 18000, timescale: 90000))
    let secondPosition = try snapshot.position(
      in: 0, at: .init(value: begin.time.value + 54000, timescale: 90000))
    let oldGeneration = await h.session.generation
    let first = Task { try await h.session.seekDVR(to: firstPosition) }
    while await h.session.generation == oldGeneration { await Task.yield() }
    let second = try await h.session.seekDVR(to: secondPosition)
    do { _ = try await first.value } catch PlaybackFailure.cancelled {}
    inputAssertEqual(await h.session.epoch, second.presentationEpoch)
    let receipt = await h.session.presentationInformation()
    XCTAssertEqual(receipt.identity?.scope.epoch, second.presentationEpoch)
  }

  func testOpenTailBuffersAndFinishedTailEndsWithoutAutomaticLiveReturn() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let range = try XCTUnwrap(snapshot.ranges.first)
    _ = try await h.session.seekDVR(to: range.begin)
    await OutputActor.run {
      (h.output.backend as! FakeOutput).currentTime = CMTime(
        value: range.end.time.value + 90000, timescale: 90000)
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .buffering, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .buffering)
    _ = try await h.dvr.finish()
    let endDeadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .ended, ContinuousClock.now < endDeadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .ended)
    XCTAssertEqual(h.server.requests.count, 1)
  }
  private func waitForPresentation(_ session: PlaybackSession) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.presentationInformation().identity == nil, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertTrue(await session.presentationInformation().identity != nil)
  }
  private func waitForLiveSubscription(_ input: LiveInputSession) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 72 * 1024 * 1024, ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertTrue(await input.statistics().reservedBytes >= 72 * 1024 * 1024)
  }

}

private final class DVRFirstPresentation: @unchecked Sendable {
  private let lock = NSLock()
  private var value: CMTime?
  func observe(_ sample: CMSampleBuffer) {
    lock.withLock { if value == nil { value = CMSampleBufferGetPresentationTimeStamp(sample) } }
  }
  var time: CMTime? { lock.withLock { value } }
}

@OutputActor private final class DVRSeekSampleBoundary {
  var audio, video: Int
  init(audio: Int, video: Int) {
    self.audio = audio
    self.video = video
  }
}
