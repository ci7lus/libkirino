// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

final class PlaybackControlsTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func setup(
    kinds: [PlaybackTrack.Kind] = [.video, .audio], finite: Bool = true
  ) -> (
    PlaybackSession, FakeOutput, FakeMediaWorker
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: kinds, finite: finite, seekable: finite)
    return (
      PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker }),
      backend, worker
    )
  }
  private var source: PlaybackSource { .file(URL(fileURLWithPath: "/fixture")) }

  func testEventsHaveIndependentSubscriptionsAndCanBeResubscribed() async {
    let (session, _, _) = await setup()
    let firstStream = await session.events()
    let secondStream = await session.events()
    let firstFailure = expectation(description: "first listener receives failure state")
    let secondFailure = expectation(description: "second listener receives failure state")
    let secondIdle = expectation(description: "second listener survives first cancellation")
    let first = Task {
      for await event in firstStream where event == .state(.failed) {
        firstFailure.fulfill()
      }
    }
    let second = Task {
      var hasFailed = false
      for await event in secondStream {
        if event == .state(.failed) {
          hasFailed = true
          secondFailure.fulfill()
        }
        if hasFailed, event == .state(.idle) {
          secondIdle.fulfill()
          break
        }
      }
    }
    defer {
      first.cancel()
      second.cancel()
    }
    await session.simulateFailure()
    await fulfillment(of: [firstFailure, secondFailure], timeout: 1)
    first.cancel()
    await first.value
    let renewedStream = await session.events()
    let renewedIdle = expectation(description: "new listener receives subsequent idle state")
    let renewed = Task {
      for await event in renewedStream where event == .state(.idle) {
        renewedIdle.fulfill()
        break
      }
    }
    defer { renewed.cancel() }
    await session.stop()
    await fulfillment(of: [secondIdle, renewedIdle], timeout: 1)
  }

  func testSlowEventSubscriberKeepsNewestEvents() async {
    let (session, _, _) = await setup()
    let stream = await session.events()
    for _ in 0..<16 {
      await session.simulateFailure()
      await session.stop()
    }
    let drained = expectation(description: "receive the 32 events retained by the stream")
    let reader = Task {
      var iterator = stream.makeAsyncIterator()
      var events = [PlaybackEvent]()
      for _ in 0..<32 {
        guard let event = await iterator.next() else { break }
        events.append(event)
      }
      XCTAssertEqual(events.count, 32)
      XCTAssertEqual(events.last, .state(.idle))
      inputAssertEqual(await session.state, .idle)
      drained.fulfill()
    }
    defer { reader.cancel() }
    await fulfillment(of: [drained], timeout: 1)
  }

  func testDroppingAnEventStreamFreesItsSlot() async {
    let (session, _, _) = await setup()
    func replaceLastStream(_ session: isolated PlaybackSession) -> AsyncStream<PlaybackEvent> {
      var streams = (0..<8).map { _ in session.events() }
      _ = streams.removeLast()
      return withExtendedLifetime(streams) { session.events() }
    }
    var iterator = await replaceLastStream(session).makeAsyncIterator()
    inputAssertEqual(await iterator.next(), .state(.idle))
  }

  func testPiPPlayCannotOverwriteStopOrPauseWhileAwaitingOutput() async throws {
    for stop in [true, false] {
      let (session, _, _) = await setup(kinds: [.audio])
      _ = try await session.prepare(PlaybackSourceContext(source))
      try await session.play()
      await session.pause()
      await session.setPictureInPictureEnabled(true)
      let previous = await session.userOperationRevision
      let hold = ControlOutputHold()
      let blocker = Task { @OutputActor in hold.block() }
      defer { hold.release() }
      let deadline = ContinuousClock.now + .seconds(2)
      while !hold.hasEntered, ContinuousClock.now < deadline { await Task.yield() }
      let play = Task { try await session.play() }
      while await session.userOperationRevision == previous, ContinuousClock.now < deadline {
        await Task.yield()
      }
      let control = Task { if stop { await session.stop() } else { await session.pause() } }
      while await session.userOperationRevision < previous + 2, ContinuousClock.now < deadline {
        await Task.yield()
      }
      inputAssertEqual(await session.userOperationRevision, previous + 2)
      hold.release()
      await blocker.value
      _ = try? await play.value
      await control.value
      inputAssertEqual(await session.state, stop ? PlaybackState.idle : .paused)
      await session.stop()
    }
  }

  @OutputActor func testVolumeAndMuteRemainIndependent() async throws {
    let (session, backend, _) = setup()
    try await session.setVolume(0.4)
    await session.setMuted(true)
    inputAssertEqual(backend.savedVolume, 1)
    inputAssertEqual(backend.outputVolume, 0)
    try await session.setVolume(0.2)
    inputAssertEqual(backend.outputVolume, 0)
    await session.setMuted(false)
    inputAssertEqual(backend.outputVolume, 1)
    for value: Float in [-1, 2.01, .nan, -.infinity, .infinity] {
      do {
        try await session.setVolume(value)
        XCTFail("invalid volume accepted")
      } catch { inputAssertEqual(error as? PlaybackFailure, .invalidValue) }
    }
    try await session.setVolume(1.1)
    try await session.setVolume(2)
    _ = try await session.prepare(PlaybackSourceContext(source))
    inputAssertEqual(backend.savedVolume, 1)
    await session.stop()
  }

  @OutputActor func testFiniteAudioOnlyRateAndPause() async throws {
    let (session, backend, _) = setup(kinds: [.audio])
    _ = try await session.prepare(PlaybackSourceContext(source))
    let generation = await session.generation
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 10, timescale: 1)), kind: .audio,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await session.receive(.media(audio, generation: generation))
    try await session.setRate(0.5)
    try await session.play()
    inputAssertEqual(backend.rate, 0.5)
    try await session.setRate(2)
    inputAssertEqual(backend.rate, 2)
    await session.pause()
    try await session.setRate(1.5)
    inputAssertEqual(backend.rate, 0)
    try await session.play()
    inputAssertEqual(backend.rate, 1.5)
    for value in [0, 0.49, 2.01, .nan, .infinity] {
      do {
        try await session.setRate(value)
        XCTFail("invalid rate accepted")
      } catch { inputAssertEqual(error as? PlaybackFailure, .invalidValue) }
    }
    await session.stop()
  }

  func testLiveRateIsUnsupported() async throws {
    let (session, _, _) = await setup(finite: false)
    _ = try await session.prepare(PlaybackSourceContext(source))
    do {
      try await session.setRate(1.5)
      XCTFail("live rate accepted")
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    await session.stop()
  }

  @OutputActor func testAudioSwitchDropsOldAudioAndPreservesVideoClock() async throws {
    let (session, backend, _) = setup()
    _ = try await session.prepare(PlaybackSourceContext(source))
    let generation = await session.generation
    let epoch = await session.epoch
    let pts = CMTime(value: 10, timescale: 1)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(at: pts), kind: .video,
          trackID: .fixture(100), nativeEpoch: 0,
          formatID: 1, bytes: 12288), generation: generation))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: pts), kind: .audio,
          trackID: .fixture(101), nativeEpoch: 0,
          formatID: 1, bytes: 19200), generation: generation))
    try await session.play()
    await session.pause()
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    await waitForAudioSelection(session, revision: 1)
    inputAssertEqual(await session.epoch, epoch)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(backend.videoPTS.count, 1)
    let sample = try SyntheticSamples.audio(at: CMTime(value: 11, timescale: 1))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .audio, trackID: .fixture(101), nativeEpoch: 0,
          formatID: 1, bytes: 1024),
        generation: generation))
    try await session.play()
    inputAssertEqual(backend.audioPTS, [pts])
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .audio, trackID: .fixture(101), nativeEpoch: 0,
          formatID: 1, bytes: 1024,
          audioRevision: 1), generation: generation))
    // A pump already in progress can deliver the sample after receive returns.
    let deadline = ContinuousClock.now + .seconds(2)
    while backend.audioPTS.count < 2, ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(backend.audioPTS, [pts, CMTime(value: 11, timescale: 1)])
    do {
      try await session.selectAudio(.specified(.fixture(100)), dualMono: .main)
      XCTFail("video selected as audio")
    } catch { inputAssertEqual(error as? PlaybackFailure, .invalidValue) }
    await session.stop()
  }

  @OutputActor func testCaptionVisibilityUsesCurrentClockAndSeekClearsImage() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let file = root.appendingPathComponent(".local/fixtures/p5-captions.ts")
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = MediaWorker()
    let workers = ControlsWorkers([worker, MediaWorker()])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { workers.next() })
    await session.setCaptionsVisible(false)
    let catalog = try await session.prepare(PlaybackSourceContext(.file(file)))
    inputAssertTrue(catalog.tracks.contains { $0.kind == .caption })
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while !worker.hasReachedEnd && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(worker.hasReachedEnd)
    await session.pause()
    inputAssertEqual(await session.captionDecodeCount, 3)
    let hiddenRenders = await session.captionRenderCount
    XCTAssertGreaterThan(
      hiddenRenders, 0, "hidden timeline must advance so past documents can be reclaimed")
    inputAssertEqual(await session.captionOverlay.image?.regions.count ?? 0, 0)
    backend.currentTime = CMTime(value: 1500, timescale: 1000)
    await session.setCaptionsVisible(true)
    await waitForCaption(session) { $0.image?.start.value == 1400 }
    let saved = await session.captionOverlay.image
    let bounds = CGRect(x: 0, y: 0, width: 1280, height: 720)
    await MainActor.run {
      session.captionOverlay.layout(in: bounds)
      inputAssertEqual(session.captionOverlay.layer.frame, bounds)
    }
    XCTAssertGreaterThan(saved?.regions.count ?? 0, 0)
    inputAssertEqual(saved?.start.value, 1400)
    await session.setCaptionsVisible(false)
    await waitForCaption(session) { !$0.isVisible && $0.image == nil }
    inputAssertTrue(await session.captionOverlay.image == nil)
    backend.currentTime = CMTime(value: 2100, timescale: 1000)
    await session.setCaptionsVisible(true)
    await waitForCaption(session) { $0.image?.start.value == 2000 }
    inputAssertEqual(await session.captionOverlay.image?.start.value, 2000)
    inputAssertEqual(await session.captionDecodeCount, 3)
    let before = saved?.regions.first?.image.dataProvider?.data as Data?
    let previousPosition = await MainActor.run { session.captionOverlay.position }
    let previousEpoch = try XCTUnwrap(previousPosition?.epoch)
    _ = try await session.seek(toElapsed: PlaybackTime(value: 400, timescale: 1000), mode: .exact)
    // A caption evaluation after the seek may already have recorded the new position.
    await waitForCaption(session) { $0.image == nil && $0.position?.epoch != previousEpoch }
    inputAssertEqual(await session.captionOverlay.image?.regions.count ?? 0, 0)
    await session.stop()
    inputAssertEqual(saved?.regions.first?.image.dataProvider?.data as Data?, before)
  }

  private func waitForCaption(
    _ session: PlaybackSession,
    _ predicate: @escaping @MainActor @Sendable (CaptionOverlay) -> Bool
  ) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < deadline {
      if await MainActor.run(body: { predicate(session.captionOverlay) }) { return }
      await Task.yield()
    }
    XCTFail("caption presentation did not reach the expected state")
  }

  @OutputActor func testAutomaticFlushReplaysBothOutputsAtSamePosition() async throws {
    let (session, backend, _) = setup()
    _ = try await session.prepare(PlaybackSourceContext(source))
    let generation = await session.generation
    let pts = CMTime(value: 10, timescale: 1)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(at: pts), kind: .video,
          trackID: .fixture(100), nativeEpoch: 0,
          formatID: 1, bytes: 12288), generation: generation))
    try await session.play()
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: pts), kind: .audio,
          trackID: .fixture(101), nativeEpoch: 0,
          formatID: 1, bytes: 19200), generation: generation))
    let epoch = await session.epoch
    backend.onEvent?(.automaticFlush(at: pts))
    let deadline = ContinuousClock.now + .seconds(1)
    while backend.videoPTS.count < 2 || backend.audioPTS.count < 2 {
      if ContinuousClock.now >= deadline {
        XCTFail("retained A/V was not replayed")
        break
      }
      await Task.yield()
    }
    inputAssertEqual(backend.videoPTS, [pts, pts])
    inputAssertEqual(backend.audioPTS, [pts, pts])
    let newEpoch = await session.epoch
    XCTAssertGreaterThan(newEpoch, epoch)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testRouteChangeDuringInitialAnchorEventuallyRestartsSupply() async throws {
    let (session, backend, _) = setup(kinds: [.video])
    _ = try await session.prepare(PlaybackSourceContext(source))
    let generation = await session.generation
    let pts = CMTime(value: 10, timescale: 1)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(at: pts), kind: .video,
          trackID: .fixture(100), nativeEpoch: 0,
          formatID: 1, bytes: 12288), generation: generation))
    backend.autoComplete = false
    let playing = Task { try await session.play() }
    inputAssertTrue(await backend.waitForFlush())
    backend.onEvent?(.routeChanged)
    let received = ContinuousClock.now + .seconds(1)
    while await session.outputEventCount == 0 && ContinuousClock.now < received {
      await Task.yield()
    }
    inputAssertEqual(await session.outputEventCount, 1)
    backend.autoComplete = true
    backend.completeFlush()
    try await playing.value
    let deadline = ContinuousClock.now + .seconds(1)
    while backend.videoPTS.isEmpty && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(backend.videoPTS, [pts])
    inputAssertEqual(backend.currentTime, pts)
    await session.stop()
  }

  @OutputActor func testOutputHistoryBackpressureIsBoundedAndReclaimsPresentedSamples()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let limits = PlaybackLimits(
      maxMediaBytes: 16384, maxPendingBytes: 32768, maxRetainedOutputFrames: 2,
      maxRetainedOutputBytes: 24576)
    let worker = FakeMediaWorker(kinds: [.video])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(source))
    let generation = await session.generation
    try await session.play()
    func waitForVideo(_ count: Int) async throws {
      let deadline = ContinuousClock.now + .seconds(1)
      while backend.videoPTS.count < count, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(1))
      }
    }
    for index in 0..<3 {
      let time = CMTime(value: 300 + Int64(index), timescale: 30)
      let media = OwnedMedia(
        sample: try SyntheticSamples.video(at: time), kind: .video,
        trackID: .fixture(100),
        nativeEpoch: 0, formatID: 1, bytes: 12288)
      // A rejected event stays with the producer, which delivers it again.
      while await !session.receive(.media(media, generation: generation)) {
        try await Task.sleep(for: .milliseconds(1))
      }
    }
    try await waitForVideo(2)
    inputAssertEqual(backend.videoPTS.count, 2)
    inputAssertEqual(await session.peakRetainedOutputBytes, 24576)
    backend.currentTime = CMTime(value: 301, timescale: 30)
    _ = await session.pump()
    try await waitForVideo(3)
    inputAssertEqual(backend.videoPTS.count, 3)
    inputAssertEqual(await session.peakRetainedOutputBytes, 24576)
    await session.stop()
  }

  @OutputActor func testPrepareOutputFailureCompletesWithoutLaunchingInput() async {
    let (session, backend, worker) = setup()
    backend.flushSucceeds = false
    let finished = expectation(description: "prepare returns output failure")
    let preparing = Task {
      do {
        _ = try await session.prepare(PlaybackSourceContext(source))
        XCTFail("failed output became ready")
      } catch { inputAssertEqual(error as? PlaybackFailure, .failed(code: -1)) }
      finished.fulfill()
    }
    await fulfillment(of: [finished], timeout: 1)
    inputAssertEqual(worker.startedGeneration, 0)
    await session.stop()
    await preparing.value
    inputAssertEqual(await session.state, .idle)
  }
}

private final class ControlsWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [any MediaWorking]
  init(_ workers: [any MediaWorking]) { self.workers = workers }
  func next() -> any MediaWorking { lock.withLock { workers.removeFirst() } }
}

private final class ControlOutputHold: @unchecked Sendable {
  private let lock = NSLock()
  private let semaphore = DispatchSemaphore(value: 0)
  private var entered = false
  var hasEntered: Bool { lock.withLock { entered } }
  func block() {
    lock.withLock { entered = true }
    semaphore.wait()
  }
  func release() { semaphore.signal() }
}
