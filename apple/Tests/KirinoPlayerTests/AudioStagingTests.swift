// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class AudioStagingTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func setup(
    kinds: [PlaybackTrack.Kind] = [.video, .audio], limits: PlaybackLimits = PlaybackLimits()
  ) async throws -> (PlaybackSession, FakeOutput, UInt64) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: kinds)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits.withoutPeriodicPump(),
      workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    return (session, backend, await session.generation)
  }

  @OutputActor private func waitUntil(_ condition: @OutputActor () async -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while !(await condition()) && ContinuousClock.now < deadline { await Task.yield() }
  }

  private func media(
    _ kind: PlaybackTrack.Kind, at seconds: Int64, bytes: Int = 12288,
    nativeEpoch: UInt64 = 0, audioRevision: UInt64 = 0, trackID: PlaybackTrackID? = nil
  ) throws -> OwnedMedia {
    let pts = CMTime(value: seconds, timescale: 1)
    return OwnedMedia(
      sample: try kind == .video
        ? SyntheticSamples.video(at: pts) : SyntheticSamples.audio(at: pts),
      kind: kind, trackID: trackID ?? .fixture(kind == .video ? 100 : 101),
      nativeEpoch: nativeEpoch,
      formatID: 1,
      bytes: bytes, audioRevision: audioRevision)
  }

  @OutputActor func testImpossibleGainWorkspaceFailsWithoutStartupRetry() async throws {
    for gain: Float in [0, 0.5, 1, 2] {
      let limits = PlaybackLimits(maxMediaBytes: 8192, maxRetainedOutputBytes: 16384)
      let (session, backend, generation) = try await setup(kinds: [.audio], limits: limits)
      let sample = try AudioGainTests.pcm(
        Array(repeating: Float(0.25), count: 2048), flags: kAudioFormatFlagIsFloat,
        bits: 32, channels: 2)
      let audio = OwnedMedia(
        sample: sample, kind: .audio, trackID: .fixture(100), nativeEpoch: 0,
        formatID: 1, bytes: 8192)
      _ = await session.receive(.media(audio, generation: generation))
      try await session.setVolume(gain)
      try await session.play()
      await waitUntil { await session.state == .failed }
      inputAssertEqual(await session.state, .failed)
      XCTAssertTrue(backend.audioPTS.isEmpty)
      XCTAssertEqual(backend.rate, 0)
      await session.stop()
    }
  }
  @OutputActor func testGainWorkspaceFitsAdmittedHistoryAndRecovery() async throws {
    for gain: Float in [0, 0.5, 1, 2] {
      let sample = try AudioGainTests.pcm(
        Array(repeating: Float(0.25), count: 2048), flags: kAudioFormatFlagIsFloat,
        bits: 32, channels: 2)
      var copyBytes = 0
      XCTAssertEqual(kirino_apple_audio_copy_cost(sample, &copyBytes), KIRINO_OK)
      let exactBudget = 8192 + copyBytes
      let limits = PlaybackLimits(maxMediaBytes: 8192, maxRetainedOutputBytes: exactBudget)
      let (session, backend, generation) = try await setup(kinds: [.audio], limits: limits)
      let audio = OwnedMedia(
        sample: sample, kind: .audio, trackID: .fixture(100), nativeEpoch: 0,
        formatID: 1, bytes: 8192)
      _ = await session.receive(.media(audio, generation: generation))
      try await session.setVolume(gain)
      try await session.play()
      await waitUntil { backend.audioPTS.count == 1 }
      XCTAssertEqual(backend.audioPTS.count, 1)
      inputAssertEqual(await session.observation().retainedOutputBytes, exactBudget)
      let epoch = await session.epoch
      backend.onEvent?(.routeChanged)
      await waitUntil { await session.epoch > epoch && backend.audioPTS.count == 2 }
      XCTAssertEqual(backend.audioPTS.count, 2)
      await session.stop()
    }
  }
  @OutputActor func testReadyFrameMeetsDeadlineWithAudioAlreadyQueued() async throws {
    let (session, backend, generation) = try await setup()
    let start = CMTime(value: 1, timescale: 1)
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    for tenth in 10...14 {
      let pts = CMTime(value: Int64(tenth), timescale: 10)
      _ = await session.receive(.media(try audio(at: pts), generation: generation))
    }
    // Advancing the output clock models time spent submitting each waiting PCM buffer.
    backend.onAudioSample = { [weak backend] _ in
      guard let backend, backend.rate > 0 else { return }
      backend.currentTime = CMTimeAdd(backend.currentTime, CMTime(value: 1, timescale: 100))
    }
    try await session.play()
    await waitUntil { backend.audioPTS.count == 5 }
    inputAssertEqual(await session.observation().droppedVideoFrames, 0)
    XCTAssertEqual(backend.videoPTS, [start])
    XCTAssertEqual(backend.audioPTS, (10...14).map { CMTime(value: Int64($0), timescale: 10) })
    await session.stop()
  }

  @OutputActor func testAudioDrainsWhileEarlierVideoIsBlockedWithoutDuplicates() async throws {
    let (session, backend, generation) = try await setup()
    backend.videoResult = .backpressure
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 2), generation: generation)))
    try await session.play()
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 3), generation: generation)))
    inputAssertTrue(
      await session.receive(.media(try media(.audio, at: 1), generation: generation)))
    inputAssertTrue(
      await session.receive(.media(try media(.audio, at: 2), generation: generation)))
    await waitUntil { backend.audioPTS.count == 2 }
    inputAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    inputAssertEqual(backend.videoPTS, [])
    backend.videoResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.videoPTS.count == 2 }
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 2, timescale: 1), CMTime(value: 3, timescale: 1)])
    inputAssertEqual(backend.audioPTS.count, 2)
    await session.stop()
  }

  @OutputActor func testFutureVideoDoesNotHideAudioUnderflow() async throws {
    let (session, backend, generation) = try await setup()
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    XCTAssertEqual(backend.audioPTS, [CMTime(value: 1, timescale: 1)])
    XCTAssertEqual(backend.rate, 1)
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0, "Unsubmitted future video cannot cover exhausted PCM")
    XCTAssertTrue(backend.videoPTS.isEmpty)
    await session.stop()
  }

  @OutputActor func testExhaustedAudioDoesNotBrieflyResumeBufferingClock() async throws {
    let (session, backend, generation) = try await setup(kinds: [.audio])
    let events = await session.events()
    let stateEvents = Task {
      var states: [PlaybackState] = []
      for await event in events {
        if case .state(let state) = event {
          states.append(state)
          if state == .idle { break }
        }
      }
      return states
    }
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 3, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)

    var recoveryRates: [Double] = []
    backend.onRate = { recoveryRates.append($0) }
    _ = await session.receive(.media(try media(.audio, at: 2), generation: generation))
    XCTAssertEqual(
      recoveryRates.filter { $0 > 0 }, [],
      "PCM ending before the frozen clock must not briefly restart it")
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)

    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, CMTime(value: 3, timescale: 1))
    await session.stop()
    let states = await stateEvents.value
    XCTAssertEqual(
      Array(states.drop { $0 != .buffering }), [.buffering, .playing, .idle],
      "Exhausted PCM must not publish a transient playing/buffering pair")
    XCTAssertEqual(
      states.filter { $0 == .playing }.count, 2,
      "Only startup and accepted future PCM may publish playing")
  }

  @OutputActor func testFutureAudioPTSResumesOriginalGap() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)
    backend.audioResult = .backpressure
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    XCTAssertEqual(backend.rate, 0, "Rejected future PCM must not restart the common clock")
    inputAssertEqual(await session.state, .buffering)
    backend.audioResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.audioPTS.count == 2 }
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, CMTime(value: 12, timescale: 10))
    XCTAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 4, timescale: 1)])
    backend.currentTime = CMTime(value: 3, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1, "Submitted future PCM preserves the original source gap")
    await session.stop()
  }

  private func audio(at time: CMTime) throws -> OwnedMedia {
    OwnedMedia(
      sample: try SyntheticSamples.audio(at: time), kind: .audio,
      trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 19200)
  }

  @OutputActor func testSmallAudioRefillsAccumulateBeforeResumingBufferingClock() async throws {
    let (session, backend, generation) = try await setup(kinds: [.audio])
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 10)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)

    var recoveryRates: [Double] = []
    backend.onRate = { recoveryRates.append($0) }
    for tick in [11, 12] {
      _ = await session.receive(
        .media(try audio(at: CMTime(value: Int64(tick), timescale: 10)), generation: generation))
      _ = await session.pump()
      inputAssertEqual(await session.state, .buffering)
      XCTAssertEqual(backend.rate, 0)
    }
    XCTAssertEqual(recoveryRates.filter { $0 > 0 }, [])
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 13, timescale: 10)), generation: generation))
    await waitUntil { await session.state == .playing && backend.rate == 1 }
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.currentTime, CMTime(value: 11, timescale: 10))
    await session.stop()
  }

  @OutputActor func testAudioRefillResumesAtInclusiveReserveBoundary() async throws {
    for (milliseconds, resumes) in [(1249, false), (1250, true)] {
      let (session, backend, generation) = try await setup(kinds: [.audio])
      _ = await session.receive(
        .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
      try await session.play()
      backend.currentTime = CMTime(value: 11, timescale: 10)
      _ = await session.pump()
      _ = await session.receive(
        .media(
          try audio(at: CMTime(value: Int64(milliseconds), timescale: 1000)),
          generation: generation))
      inputAssertEqual(await session.state, resumes ? .playing : .buffering)
      XCTAssertEqual(backend.rate, resumes ? 1 : 0)
      await session.stop()
    }
  }

  @OutputActor func testShortAudioTailResumesWhenInputOrTrackEnds() async throws {
    for entireInputEnded in [false, true] {
      let (session, backend, generation) = try await setup(kinds: [.audio])
      _ = await session.receive(
        .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
      try await session.play()
      backend.currentTime = CMTime(value: 11, timescale: 10)
      _ = await session.pump()
      _ = await session.receive(
        .media(try audio(at: CMTime(value: 11, timescale: 10)), generation: generation))
      inputAssertEqual(await session.state, .buffering)
      XCTAssertEqual(backend.rate, 0)
      _ = await session.receive(
        entireInputEnded
          ? .ended(generation: generation) : progress(generation, audioDrained: true))
      inputAssertEqual(await session.state, .playing)
      XCTAssertEqual(backend.rate, 1)
      await session.stop()
    }
  }

  @OutputActor func testAudioCapacityAllowsShortRefillToAdvanceClock() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 10)
    _ = await session.pump()
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 11, timescale: 10)), generation: generation))
    inputAssertEqual(await session.state, .buffering)
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(.video, at: 2), generation: generation))
    backend.audioResult = .backpressure
    backend.videoResult = .accepted
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 12, timescale: 10)), generation: generation))
    await waitUntil {
      await session.state == .playing && backend.rate == 1 && backend.videoPTS.count == 1
    }
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.audioPTS.count, 2)
    XCTAssertEqual(backend.videoPTS.count, 1)
    inputAssertEqual(await session.state, .playing)
    await session.stop()
  }

  @OutputActor func testAudioHistoryCapacityAllowsShortRefillToAdvanceClock() async throws {
    let (session, backend, generation) = try await setup(
      kinds: [.audio], limits: PlaybackLimits(maxRetainedOutputFrames: 1))
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 10)
    _ = await session.pump()
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 11, timescale: 10)), generation: generation))
    inputAssertEqual(await session.state, .buffering)
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 12, timescale: 10)), generation: generation))
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.audioPTS.count, 2)
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    XCTAssertEqual(backend.audioPTS.count, 3)
    await session.stop()
  }

  @OutputActor func testVideoCapacityDoesNotReleaseShortAudioRefill() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 1, timescale: 1)), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 10)
    _ = await session.pump()
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(.video, at: 2), generation: generation))
    _ = await session.receive(
      .media(try audio(at: CMTime(value: 11, timescale: 10)), generation: generation))
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)
    XCTAssertEqual(backend.audioPTS.count, 2)
    XCTAssertTrue(backend.videoPTS.isEmpty)
    await session.stop()
  }

  private func progress(_ generation: UInt64, bytes: UInt64 = 0, audioDrained: Bool = false)
    -> WorkerEvent
  {
    .progress(
      WorkerProgress(
        epoch: 0, audioDrained: audioDrained, videoDrained: false,
        inputBytes: bytes, audioRevision: 0, videoRevision: 0,
        videoOverflows: 0), generation: generation)
  }
  @OutputActor func testTemporaryMissingAudioRejoinsWithoutSelection() async throws {
    let limits = PlaybackLimits(maxRecoveryBytes: 1024)
    let (session, backend, generation) = try await setup(limits: limits)
    _ = await session.receive(progress(generation))
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    _ = await session.receive(progress(generation, bytes: 2048))
    _ = await session.receive(.media(try media(.video, at: 3), generation: generation))
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    _ = await session.receive(.media(try media(.audio, at: 0), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    await waitUntil { backend.audioPTS.count == 2 }
    XCTAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 4, timescale: 1)])
    inputAssertEqual(await session.audioSelectionSnapshot.requestedRevision, 0)
    backend.currentTime = CMTime(value: 42, timescale: 10)
    _ = await session.pump()
    await waitUntil { await session.state == .buffering }
    inputAssertEqual(await session.state, .buffering)
    await session.stop()
  }
  @OutputActor func testTemporaryMissingAudioNamesTheRecoveryBoundItReached() async throws {
    let limits = PlaybackLimits(maxRecoveryBytes: 1024)
    let (session, backend, generation) = try await setup(limits: limits)
    let stream = await session.events()
    let observed = Task<PlaybackDiagnostic?, Never> {
      for await event in stream { if case .diagnostic(let value) = event { return value } }
      return nil
    }
    _ = await session.receive(progress(generation))
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    _ = await session.receive(progress(generation, bytes: 2048))
    let value = await observed.value
    let diagnostic = try XCTUnwrap(value)
    await session.stop()
    XCTAssertEqual(diagnostic.cause, .audioTemporarilyMissing(.bytes, limit: 1024, used: 2048))
    XCTAssertTrue(diagnostic.recoverable)
    XCTAssertEqual(diagnostic.context?.generation, generation)
  }
  @OutputActor func testAudioEOFReleasesBarrierWithVideoPending() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    try await session.play()
    XCTAssertEqual(backend.rate, 0)
    XCTAssertTrue(backend.videoPTS.isEmpty)
    _ = await session.receive(progress(generation, audioDrained: true))
    XCTAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    XCTAssertEqual(backend.rate, 1)
    await session.stop()
  }
  @OutputActor func testAudioEOFCannotRunPastBackpressuredTailPCM() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 12, timescale: 10)
    backend.audioResult = .backpressure
    _ = await session.receive(.media(try media(.audio, at: 2), generation: generation))
    _ = await session.receive(progress(generation, audioDrained: true))
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)
    _ = await session.receive(.ended(generation: generation))
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)
    backend.audioResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.audioPTS.count == 2 }
    XCTAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    XCTAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testRefusedLateAudioMovesBufferingClockBackToTheAudio() async throws {
    let limits = PlaybackLimits(maxLateAudioRefusalMilliseconds: 30)
    let (session, backend, generation) = try await setup(limits: limits)
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    let flushes = backend.physicalFlushCount
    backend.currentTime = CMTime(value: 3, timescale: 1)
    backend.audioResult = .backpressure
    let audioPTS = (0..<3).map { CMTime(value: 20 + $0, timescale: 10) }
    for time in audioPTS {
      _ = await session.receive(.media(try audio(at: time), generation: generation))
    }
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.physicalFlushCount, flushes, "A brief refusal keeps the output")
    XCTAssertEqual(backend.currentTime, CMTime(value: 3, timescale: 1))

    try await Task.sleep(for: .milliseconds(50))
    _ = await session.pump()
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertEqual(backend.currentTime, audioPTS[0])

    backend.audioResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.rate == 1 }
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(backend.audioPTS, [CMTime(value: 1, timescale: 1)] + audioPTS)
    await session.stop()
  }

  @OutputActor func testActiveUnderflowDeadlineExcludesPauseAndRendererWait() async throws {
    let limits = PlaybackLimits(maxRecoveryMilliseconds: 30)
    let (session, backend, generation) = try await setup(limits: limits)
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 12, timescale: 10)
    _ = await session.pump()
    await session.pause()
    try await Task.sleep(for: .milliseconds(50))
    try await session.play()
    _ = await session.receive(.media(try media(.video, at: 3), generation: generation))
    inputAssertEqual(await session.state, .buffering)
    XCTAssertEqual(backend.rate, 0)
    backend.audioResult = .backpressure
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    try await Task.sleep(for: .milliseconds(50))
    _ = await session.pump()
    XCTAssertEqual(backend.rate, 0)
    backend.audioResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.rate == 1 }
    XCTAssertEqual(backend.rate, 1)
    backend.currentTime = CMTime(value: 42, timescale: 10)
    _ = await session.pump()
    try await Task.sleep(for: .milliseconds(50))
    _ = await session.receive(.media(try media(.video, at: 6), generation: generation))
    _ = await session.pump()
    await waitUntil { await session.state == .playing }
    inputAssertEqual(await session.state, .playing)
    await waitUntil { backend.rate == 1 }
    XCTAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testStartupEnqueuesAudioBeforePositiveClockAndUsesEarliestPTS() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 5), generation: generation)))
    inputAssertTrue(
      await session.receive(.media(try media(.audio, at: 4), generation: generation)))
    var firstPositive: (CMTime, Int)?
    backend.onRate = { rate in
      if rate > 0, firstPositive == nil {
        firstPositive = (backend.currentTime, backend.audioPTS.count)
      }
    }
    try await session.play()
    await waitUntil { firstPositive != nil && backend.videoPTS.count == 1 }
    inputAssertEqual(firstPositive?.0, CMTime(value: 4, timescale: 1))
    inputAssertEqual(firstPositive?.1, 1)
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testStartupWaitsForAdvertisedAudioAfterVideoArrives() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.videoPTS, [])
    inputAssertTrue(
      await session.receive(.media(try media(.audio, at: 4), generation: generation)))
    inputAssertEqual(backend.currentTime, CMTime(value: 4, timescale: 1))
    inputAssertEqual(backend.rate, 1)
    inputAssertEqual(backend.audioPTS.count, 1)
    await session.stop()
  }

  @OutputActor func testAdvertisedButAbsentAudioFallsBackAtEOF() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    _ = await session.receive(.ended(generation: generation))
    await waitUntil { backend.videoPTS.count == 1 }
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testAdvertisedButAbsentAudioFallsBackAtCapacityWithoutLosingIncoming()
    async throws
  {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let (session, backend, generation) = try await setup(limits: limits)
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    let next = WorkerEvent.media(try media(.video, at: 6), generation: generation)
    inputAssertFalse(await session.receive(next))
    await waitUntil { backend.videoPTS.count == 1 }
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    inputAssertTrue(await session.receive(next))
    await waitUntil { backend.videoPTS.count == 2 }
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 5, timescale: 1), CMTime(value: 6, timescale: 1)])
    inputAssertTrue(await session.peakPendingBytes <= limits.maxPendingBytes)
    await session.stop()
  }

  @OutputActor func testCountLimitReservesOneAcknowledgedWorkerEvent() async throws {
    let limits = PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 1024)
    let (session, _, generation) = try await setup(kinds: [.video], limits: limits)
    for seconds in 0..<31 {
      inputAssertTrue(
        await session.receive(
          .media(try media(.video, at: Int64(seconds), bytes: 1), generation: generation))
      )
    }
    let incoming = WorkerEvent.media(
      try media(.video, at: 31, bytes: 1), generation: generation)
    inputAssertFalse(await session.receive(incoming))
    inputAssertEqual(await session.peakPendingBytes, 32)
    try await session.play()
    inputAssertTrue(await session.receive(incoming))
    await session.stop()
  }

  @OutputActor func testByteLimitReservesMaximumIncomingAndRetainsStagedMedia() async throws {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let (session, backend, generation) = try await setup(kinds: [.video], limits: limits)
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 1), generation: generation)))
    let incoming = WorkerEvent.media(try media(.video, at: 2), generation: generation)
    inputAssertFalse(await session.receive(incoming))
    inputAssertEqual(await session.state, .ready)
    inputAssertTrue(await session.peakPendingBytes <= limits.maxPendingBytes)
    try await session.play()
    inputAssertTrue(await session.receive(incoming))
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testAudioOnlyStartupDoesNotWaitForVideo() async throws {
    let (session, backend, generation) = try await setup(kinds: [.audio])
    let applied = await session.audioSelectionSnapshot.appliedTrack
    inputAssertTrue(
      await session.receive(
        .media(
          try media(.audio, at: 1, trackID: try XCTUnwrap(applied)),
          generation: generation)))
    try await session.play()
    inputAssertEqual(backend.audioPTS, [CMTime(value: 1, timescale: 1)])
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }
  @OutputActor func testBlockedAudioDoesNotHoldReadyVideo() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    await waitUntil { backend.audioPTS.count == 1 && backend.videoPTS.count == 1 }
    backend.audioResult = .backpressure
    _ = await session.receive(.media(try media(.audio, at: 2), generation: generation))
    _ = await session.receive(.media(try media(.video, at: 2), generation: generation))
    await waitUntil { backend.videoPTS.count == 2 }
    inputAssertEqual(backend.audioPTS, [CMTime(value: 1, timescale: 1)])
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    backend.audioResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.audioPTS.count == 2 }
    inputAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    inputAssertEqual(backend.videoPTS.count, 2)
    await session.stop()
  }

  @OutputActor func testDisconnectedSourceWithoutAdvertisedAudioDrainsVideoThenFails()
    async throws
  {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(
      await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    _ = await session.receive(.failed(.failed(code: 6), generation: generation))
    await waitUntil { backend.videoPTS.count == 1 }
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    backend.currentTime = CMTime(value: 6, timescale: 1)
    _ = await session.pump()
    await waitUntil { await session.state == .failed }
    inputAssertEqual(await session.state, .failed)
    await session.stop()
  }

  @OutputActor func testAudioSelectionDropsAllStagedOldRevisionAndKeepsVideo() async throws {
    let (session, backend, generation) = try await setup()
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    await session.pause()
    _ = await session.receive(.media(try media(.audio, at: 2), generation: generation))
    _ = await session.receive(.media(try media(.video, at: 2), generation: generation))
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    _ = await session.receive(.media(try media(.audio, at: 3), generation: generation))
    _ = await session.receive(
      .media(try media(.audio, at: 4, audioRevision: 1), generation: generation))
    try await session.play()
    await waitUntil { backend.audioPTS.count == 2 }
    inputAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 4, timescale: 1)])
    backend.videoResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.videoPTS.count == 2 }
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testNativeEpochDropsStagedHistoryAndRestoresAudioStartupBarrier() async throws {
    let (session, backend, generation) = try await setup()
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(.video, at: 10), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 10), generation: generation))
    try await session.play()
    await session.pause()
    _ = await session.receive(.media(try media(.audio, at: 11), generation: generation))
    _ = await session.receive(
      .media(try media(.video, at: 20, nativeEpoch: 1), generation: generation))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    _ = await session.receive(.media(try media(.audio, at: 9), generation: generation))
    _ = await session.receive(
      .media(try media(.audio, at: 19, nativeEpoch: 1), generation: generation))
    backend.videoResult = .accepted
    _ = await session.pump()
    await waitUntil { backend.videoPTS.count == 1 && backend.audioPTS.count == 2 }
    inputAssertEqual(backend.videoPTS, [CMTime(value: 20, timescale: 1)])
    inputAssertEqual(
      backend.audioPTS, [CMTime(value: 10, timescale: 1), CMTime(value: 19, timescale: 1)])
    inputAssertEqual(backend.currentTime, CMTime(value: 19, timescale: 1))
    await session.stop()
  }

  @OutputActor func testOutputRecoveryBeforeInitialAudioPreservesStartupBarrier() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    try await session.play()
    let epoch = await session.epoch
    backend.onEvent?(.routeChanged)
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.epoch == epoch && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await session.epoch > epoch)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.videoPTS, [])
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    while backend.audioPTS.isEmpty && ContinuousClock.now < deadline { await Task.yield() }
    await waitUntil { backend.rate == 1 }
    inputAssertEqual(backend.audioPTS, [CMTime(value: 4, timescale: 1)])
    inputAssertEqual(backend.currentTime, CMTime(value: 4, timescale: 1))
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testRecoveryReplaysAudioBeforeStagedAudioAndVideo() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 1), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 1), generation: generation))
    try await session.play()
    await session.pause()
    _ = await session.receive(.media(try media(.video, at: 2), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 2), generation: generation))
    let count = backend.mediaKinds.count
    let epoch = await session.epoch
    backend.onEvent?(.automaticFlush(at: CMTime(value: 1, timescale: 1)))
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.epoch == epoch && ContinuousClock.now < deadline { await Task.yield() }
    try await session.play()
    while backend.mediaKinds.count < count + 4 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(
      Array(backend.mediaKinds.dropFirst(count)), [.audio, .audio, .video, .video])
    inputAssertEqual(
      backend.audioPTS,
      [
        CMTime(value: 1, timescale: 1), CMTime(value: 1, timescale: 1),
        CMTime(value: 2, timescale: 1),
      ])
    await session.stop()
  }

  @OutputActor func testAudioSelectionDuringInitialFlushReanchorsRemainingMedia() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    backend.autoComplete = false
    let playing = Task { try await session.play() }
    inputAssertTrue(await backend.waitForFlush())
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    backend.autoComplete = true
    backend.completeFlush()
    try await playing.value
    _ = await session.receive(
      .media(try media(.audio, at: 6, audioRevision: 1), generation: generation))
    await waitUntil { backend.rate == 1 && backend.videoPTS.count == 1 }
    inputAssertEqual(backend.audioPTS, [CMTime(value: 6, timescale: 1)])
    inputAssertEqual(backend.currentTime, CMTime(value: 5, timescale: 1))
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testAudioSelectionDuringCapacityFallbackFlushWaitsForSelectedAudio()
    async throws
  {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let (session, backend, generation) = try await setup(limits: limits)
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    try await session.play()
    backend.autoComplete = false
    let receiving = Task {
      await session.receive(.media(try media(.video, at: 6), generation: generation))
    }
    inputAssertTrue(await backend.waitForFlush())
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    backend.autoComplete = true
    backend.completeFlush()
    inputAssertFalse(try await receiving.value)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.mediaKinds, [])
    _ = await session.receive(
      .media(try media(.audio, at: 4, bytes: 1024, audioRevision: 1), generation: generation))
    await waitUntil { backend.rate == 1 && backend.videoPTS.count == 1 }
    inputAssertEqual(backend.audioPTS, [CMTime(value: 4, timescale: 1)])
    inputAssertEqual(backend.currentTime, CMTime(value: 4, timescale: 1))
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testStopDuringAudioAnchorFlushCannotSupplyStagedMedia() async throws {
    let (session, backend, generation) = try await setup()
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    backend.autoComplete = false
    let playing = Task { try await session.play() }
    inputAssertTrue(await backend.waitForFlush())
    let stopping = Task { await session.stop() }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.state != .idle && ContinuousClock.now < deadline { await Task.yield() }
    backend.autoComplete = true
    backend.completeFlush()
    try await playing.value
    await stopping.value
    _ = await session.receive(.media(try media(.audio, at: 6), generation: generation))
    inputAssertEqual(backend.mediaKinds, [])
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.state, .idle)
  }

  @OutputActor func testAudioSelectionDuringSeekFlushWaitsAndReanchorsRemainingMedia()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let original = FakeMediaWorker()
    let seekingWorker = FakeMediaWorker(firstMedia: try media(.video, at: 5))
    let accepted = expectation(description: "seek video staged before audio")
    seekingWorker.onMediaAccepted = { accepted.fulfill() }
    let workers = AudioStagingWorkers([original, seekingWorker])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { workers.next() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let seeking = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 4, timescale: 1), mode: .exact)
    }
    await fulfillment(of: [accepted], timeout: 1)
    let generation = await session.generation
    backend.autoComplete = false
    let receiving = Task {
      await session.receive(.media(try media(.audio, at: 4), generation: generation))
    }
    inputAssertTrue(await backend.waitForFlush())
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    backend.autoComplete = true
    backend.completeFlush()
    _ = try await receiving.value
    inputAssertEqual(await session.state, .preparing)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.mediaKinds, [])
    _ = await session.receive(
      .media(try media(.audio, at: 6, audioRevision: 1), generation: generation))
    let result = try await seeking.value
    inputAssertEqual(result.actual.mediaTime.cmTime, CMTime(value: 5, timescale: 1))
    inputAssertEqual(backend.currentTime, CMTime(value: 5, timescale: 1))
    inputAssertEqual(await session.state, .paused)
    try await session.play()
    inputAssertEqual(backend.audioPTS, [CMTime(value: 6, timescale: 1)])
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testAudioSelectionDuringRecoveryFlushReanchorsUnstartedAudio() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.audioResult = .backpressure
    let output = AppleOutput(backend: backend)
    let worker = FakeMediaWorker()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try media(.video, at: 5), generation: generation))
    _ = await session.receive(.media(try media(.audio, at: 4), generation: generation))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.mediaKinds, [])
    backend.autoComplete = false
    backend.onEvent?(.routeChanged)
    inputAssertTrue(await backend.waitForFlush())
    let recoveryEpoch = await session.epoch
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    backend.autoComplete = true
    backend.completeFlush()
    await waitUntil { output.audioEpoch == recoveryEpoch }
    backend.audioResult = .accepted
    _ = await session.receive(
      .media(try media(.audio, at: 6, audioRevision: 1), generation: generation))
    await waitUntil { backend.rate == 1 && backend.videoPTS.count == 1 }
    inputAssertEqual(backend.audioPTS, [CMTime(value: 6, timescale: 1)])
    inputAssertEqual(backend.currentTime, CMTime(value: 5, timescale: 1))
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @OutputActor func testSeekWaitsForAudioAndPreservesPauseOrResume() async throws {
    for resume in [false, true] {
      let backend = FakeOutput()
      backend.autoComplete = true
      let original = FakeMediaWorker()
      let seekingWorker = FakeMediaWorker(firstMedia: try media(.video, at: 5))
      let accepted = expectation(description: "seek video staged before audio")
      seekingWorker.onMediaAccepted = { accepted.fulfill() }
      let workers = AudioStagingWorkers([original, seekingWorker])
      let session = PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { workers.next() })
      _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
      if resume { try await session.play() }
      var completed = false
      let seeking = Task {
        let result = try await session.seek(
          toElapsed: PlaybackTime(value: 4, timescale: 1), mode: .exact)
        completed = true
        return result
      }
      await fulfillment(of: [accepted], timeout: 1)
      inputAssertFalse(completed)
      inputAssertEqual(backend.rate, 0)
      _ = await session.receive(
        .media(try media(.audio, at: 5), generation: await session.generation))
      let result = try await seeking.value
      inputAssertEqual(result.actual.mediaTime.cmTime, CMTime(value: 5, timescale: 1))
      inputAssertEqual(await session.state, resume ? .playing : .paused)
      if resume {
        inputAssertEqual(backend.mediaKinds.first, .audio)
      } else {
        inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
        inputAssertTrue(backend.audioPTS.isEmpty)
        inputAssertEqual(backend.rate, 0)
        try await session.play()
        inputAssertEqual(backend.mediaKinds, [.video, .audio])
      }
      inputAssertEqual(backend.rate, 1)
      await session.stop()
    }
  }

}

private final class AudioStagingWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [any MediaWorking]
  init(_ workers: [any MediaWorking]) { self.workers = workers }
  func next() -> any MediaWorking { lock.withLock { workers.removeFirst() } }
}
