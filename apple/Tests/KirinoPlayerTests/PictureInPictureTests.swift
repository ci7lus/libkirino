// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

@MainActor final class PictureInPictureTests: XCTestCase {
  private func wait(_ predicate: () -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(1)
    while !predicate(), ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertTrue(predicate())
  }
  func testStartCompletesOnlyOnDidStart() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    XCTAssertEqual(factory.controllers[0].starts, 1)
    factory.controllers[0].didStart()
    try await start.value
    XCTAssertEqual(lifecycle.state, .active)
    factory.controllers[0].didStop()
    XCTAssertEqual(lifecycle.state, .ready)
  }
  func testExplicitSeekModeAppliesOnlyToTheStartedEpisode() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    let start = Task { try await lifecycle.start(seekMode: .exact) }
    try await wait { lifecycle.state == .starting }
    let controller = try XCTUnwrap(factory.controllers.first)
    controller.didStart()
    try await start.value
    XCTAssertEqual(controller.callbacks.seekMode(), .exact)

    try await lifecycle.start()
    XCTAssertEqual(controller.callbacks.seekMode(), .exact)
    controller.didStop(.returnedInline)
    XCTAssertTrue(controller.automaticStartEnabled)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .active)
    XCTAssertEqual(controller.callbacks.seekMode(), .approximate)
  }
  func testLateStartAfterStopCannotReactivate() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    let controller = factory.controllers[0]
    let stop = Task { await lifecycle.stop() }
    try await wait { controller.stops == 1 }
    XCTAssertEqual(lifecycle.state, .stopping)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .stopping)
    XCTAssertGreaterThanOrEqual(controller.stops, 2)
    controller.didStop()
    await stop.value
    do {
      try await start.value
      XCTFail("Cancelled start completed")
    } catch { XCTAssertEqual(error as? PictureInPictureFailure, .cancelled) }
    XCTAssertEqual(lifecycle.state, .ready)
  }
  func testOldControllerCallbackCannotCompleteNewStart() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let first = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    let old = factory.controllers[0]
    old.fail()
    do {
      try await first.value
      XCTFail("Failed start completed")
    } catch {}
    let second = Task { try await lifecycle.start() }
    try await wait { factory.controllers.count == 2 && lifecycle.state == .starting }
    old.didStart()
    old.didStop()
    old.fail()
    XCTAssertEqual(lifecycle.state, .starting)
    factory.controllers[1].didStart()
    try await second.value
    XCTAssertEqual(lifecycle.state, .active)
    factory.controllers[1].didStop()
  }
  func testStartFailureKeepsNormalPlayback() async throws {
    let factory = FakePictureInPictureFactory()
    let session = try await fakeSession()
    var retired = 0
    let lifecycle = PictureInPictureLifecycle(
      supported: true, factory: { factory.make($0) },
      retire: {
        retired += 1
        await session.setPictureInPictureEnabled(false)
      })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    factory.controllers[0].fail()
    do {
      try await start.value
      XCTFail("Failed start completed")
    } catch { XCTAssertEqual(error as? PictureInPictureFailure, .startFailed) }
    XCTAssertEqual(lifecycle.state, .failed)
    try await wait { retired == 1 }
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(await session.activeWorkers, 1)
    await session.stop()
  }
  func testStopIsIdempotent() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    await lifecycle.stop()
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    let controller = factory.controllers[0]
    controller.didStart()
    try await start.value
    let first = Task { await lifecycle.stop() }
    let second = Task { await lifecycle.stop() }
    try await wait { controller.stops == 1 }
    XCTAssertEqual(lifecycle.state, .stopping)
    controller.didStop()
    await first.value
    await second.value
    await lifecycle.stop()
    XCTAssertEqual(controller.stops, 1)
  }
}

extension PictureInPictureTests {
  func testUnknownDurationIsOpenEndedAndSkipCompletesOnce() async throws {
    let current = PlaybackTime(value: 8, timescale: 1)
    XCTAssertTrue(
      PictureInPictureRange.make(
        hasContent: true, live: false,
        known: nil, current: current
      ).duration.isPositiveInfinity)
    let live = PictureInPictureRange.make(
      hasContent: true, live: true, known: nil, current: current)
    XCTAssertTrue(live.duration.isPositiveInfinity)
    let known = SeekTimeRange(
      evidence: .containerTiming,
      start: PlaybackTime(value: 7, timescale: 1), end: PlaybackTime(value: 12, timescale: 1))
    XCTAssertEqual(
      PictureInPictureRange.make(
        hasContent: true, live: false,
        known: known, current: current),
      CMTimeRange(
        start: CMTime(value: 7, timescale: 1), duration: CMTime(value: 5, timescale: 1)))
    XCTAssertTrue(
      PictureInPictureRange.make(
        hasContent: true, live: false,
        known: known, current: known.end
      ).duration.isPositiveInfinity)
    XCTAssertFalse(
      PictureInPictureRange.make(
        hasContent: false, live: true,
        known: nil, current: current
      ).isValid)
    var completions: [Bool] = []
    let completion = PictureInPictureCompletion(timeout: .milliseconds(20)) {
      completions.append($0)
    }
    completion.finish(true)
    completion.finish(false)
    try await Task.sleep(for: .milliseconds(30))
    XCTAssertEqual(completions, [true])
  }
  func testTimeoutsAndInvalidationResolveCallbacksOnce() async throws {
    var completions: [Bool] = []
    let completion = PictureInPictureCompletion(timeout: .milliseconds(10)) {
      completions.append($0)
    }
    try await Task.sleep(for: .milliseconds(30))
    completion.finish(true)
    XCTAssertEqual(completions, [false])
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(
      supported: true, timeout: .milliseconds(10), factory: { factory.make($0) })
    do {
      try await lifecycle.start()
      XCTFail("No didStart completed start")
    } catch { XCTAssertEqual(error as? PictureInPictureFailure, .timeout) }
    XCTAssertEqual(lifecycle.state, .failed)
    factory.controllers[0].didStart()
    XCTAssertEqual(lifecycle.state, .failed)
  }
  func testQueriesInvalidateAndSubscribersAreBounded() async throws {
    let cache = PictureInPictureQueryCache()
    cache.update(paused: false, range: CMTimeRange(start: .zero, duration: .positiveInfinity))
    XCTAssertFalse(cache.paused)
    XCTAssertTrue(cache.range.duration.isPositiveInfinity)
    cache.invalidate()
    cache.update(paused: false, range: CMTimeRange(start: .zero, duration: .positiveInfinity))
    XCTAssertTrue(cache.paused)
    XCTAssertFalse(cache.range.isValid)
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(
      supported: true, operationRevision: .max, factory: { factory.make($0) })
    var streams = (0..<8).map { _ in lifecycle.updates() }
    var overflow = lifecycle.updates().makeAsyncIterator()
    let extra = await overflow.next()
    XCTAssertNil(extra)
    do {
      try await lifecycle.start()
      XCTFail("Operation revision wrapped")
    } catch {}
    XCTAssertEqual(lifecycle.operationRevision, .max)
    XCTAssertTrue(factory.controllers.isEmpty)
    streams.removeAll()
  }
}

extension PictureInPictureTests {
  private func fakeSession() async throws -> PlaybackSession {
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { FakeMediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    try await session.play()
    return session
  }
  func testBackgroundAndPiPExitPreserveApplicationIntent() async throws {
    let session = try await fakeSession()
    await session.setPictureInPictureEnabled(true)
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(
      supported: true, factory: { factory.make($0) },
      retire: { await session.setPictureInPictureEnabled(false) })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    factory.controllers[0].didStart()
    try await start.value
    factory.controllers[0].didStop()
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(await session.activeWorkers, 1)
    await session.stop()
  }
  func testCapabilityChangesDuringSkip() async throws {
    let session = try await fakeSession()
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    let available = await session.inputCapabilities
    let capabilities = try XCTUnwrap(available)
    let generation = await session.generation
    let changed = InputCapabilitySnapshot(
      sourceID: capabilities.sourceID,
      revision: capabilities.revision + 1, finite: true, reopenable: true,
      byteLength: capabilities.byteLength, byteSeek: .available, timeSeek: .available,
      knownTimeRange: SeekTimeRange(
        evidence: .containerTiming,
        start: PlaybackTime(value: 0, timescale: 1),
        end: PlaybackTime(value: 10, timescale: 1)),
      identityEvidence: capabilities.identityEvidence, evidence: capabilities.evidence)
    _ = await session.receive(.capabilities(changed, generation: generation))
    inputAssertFalse(
      await session.pictureInPictureSkip(
        CMTime(value: 1, timescale: 1),
        sourceIncarnation: snapshot.sourceIncarnation,
        capabilityRevision: snapshot.capabilityRevision) != nil)
    inputAssertEqual(await session.generation, generation)
    await session.stop()
    await session.pictureInPictureSetPlaying(
      true, sourceIncarnation: snapshot.sourceIncarnation)
    inputAssertEqual(await session.state, .idle)
  }
  func testLivePlayPauseUsesFreshHeadersAndStopsReceiver() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = PictureInPictureHeaders()
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: server.url, kind: .live,
            headers: { ["X-Attempt": String(await headers.next())] }))))
    let incarnation = await session.pictureInPicturePlaybackSnapshot().sourceIncarnation
    await session.pictureInPictureSetPlaying(true, sourceIncarnation: incarnation)
    await session.pictureInPictureSetPlaying(false, sourceIncarnation: incarnation)
    inputAssertEqual(await session.activeWorkers, 0)
    XCTAssertEqual(server.activeConnections, 0)
    await session.pictureInPictureSetPlaying(true, sourceIncarnation: incarnation)
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].contains("X-Attempt: 1"))
    if server.requests.count > 1 { XCTAssertTrue(server.requests[1].contains("X-Attempt: 2")) }
    await session.stop()
  }
}
private actor PictureInPictureHeaders {
  private var count = 0
  func next() -> Int {
    count += 1
    return count
  }
}

extension PictureInPictureTests {
  func testCancelledPreparationRetiresLateController() async throws {
    let factory = FakePictureInPictureFactory()
    let gate = PictureInPicturePreparationGate()
    let lifecycle = PictureInPictureLifecycle(
      supported: true,
      factory: { callbacks in
        await gate.wait()
        return factory.make(callbacks)
      })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .preparing && gate.entered }
    await lifecycle.stop()
    gate.open()
    try await wait { factory.controllers.first?.invalidated == true }
    XCTAssertTrue(factory.controllers[0].retired)
    do {
      try await start.value
      XCTFail("Cancelled preparation started")
    } catch {}
    XCTAssertEqual(lifecycle.state, .idle)
  }
  func testPossibilityChangeStartsOnlyCurrentController() async throws {
    let factory = FakePictureInPictureFactory()
    factory.possible = false
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let start = Task { try await lifecycle.start() }
    try await wait { factory.controllers.count == 1 && lifecycle.state == .ready }
    let controller = factory.controllers[0]
    XCTAssertEqual(controller.starts, 0)
    controller.possible = true
    controller.callbacks.event(controller, .possibleChanged)
    try await wait { lifecycle.state == .starting }
    controller.didStart()
    try await start.value
    controller.didStop()
  }
  func testObservationUnavailableRequiresContinuousActiveDeadline() {
    var gate = PictureInPictureObservationGate()
    let now = ContinuousClock.now
    XCTAssertNil(gate.check(active: true, submitted: true, observed: false, at: now))
    XCTAssertNil(
      gate.check(active: true, submitted: true, observed: false, at: now + .seconds(4)))
    XCTAssertNil(
      gate.check(active: true, submitted: true, observed: true, at: now + .seconds(4)))
    XCTAssertNil(
      gate.check(active: true, submitted: true, observed: false, at: now + .seconds(5)))
    XCTAssertEqual(
      gate.check(active: true, submitted: true, observed: false, at: now + .seconds(10)),
      .observationUnavailable)
    XCTAssertNil(
      gate.check(active: false, submitted: true, observed: false, at: now + .seconds(11)))
  }
}
@MainActor private final class PictureInPicturePreparationGate {
  private var continuation: CheckedContinuation<Void, Never>?
  private(set) var entered = false
  func wait() async {
    entered = true
    await withCheckedContinuation { continuation = $0 }
  }
  func open() {
    continuation?.resume()
    continuation = nil
  }
}

#if os(iOS)
  import AVFoundation
  import UIKit

  extension PictureInPictureTests {
    func testSourceViewOwnsGeometryAndRetiresOnlyItsLayer() {
      let parent = UIView(frame: CGRect(x: 0, y: 0, width: 320, height: 180))
      let source = PictureInPictureSourceView(frame: parent.bounds)
      parent.addSubview(source)
      let display = AVSampleBufferDisplayLayer()
      XCTAssertTrue(source.host(display))
      XCTAssertEqual(display.frame, source.bounds)
      XCTAssertFalse(source.isReady(for: display), "An unattached view has no active scene")
      XCTAssertFalse(source.host(AVSampleBufferDisplayLayer()))
      source.bounds.size = CGSize(width: 640, height: 360)
      source.setNeedsLayout()
      source.layoutIfNeeded()
      XCTAssertEqual(display.frame, source.bounds)
      source.unhost(AVSampleBufferDisplayLayer())
      XCTAssertNotNil(display.superlayer)
      source.unhost(display)
      XCTAssertNil(display.superlayer)
      XCTAssertTrue(source.superview === parent)
      XCTAssertTrue(source.host(display))
      source.unhost(display)
    }
  }
#endif

extension PictureInPictureTests {
  func testPlaybackEndStopsActiveOrStartingNormallyAndOnlyOnce() async throws {
    for active in [false, true] {
      let factory = FakePictureInPictureFactory()
      let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
      let start = Task { try await lifecycle.start() }
      try await wait { lifecycle.state == .starting }
      let controller = factory.controllers[0]
      if active {
        controller.didStart()
        try await start.value
      }
      controller.callbacks.event(controller, .playbackEnded)
      controller.callbacks.event(controller, .playbackEnded)
      try await wait { controller.stops == 1 }
      XCTAssertEqual(lifecycle.state, .idle)
      XCTAssertNil(lifecycle.failure)
      controller.didStop()
      _ = try? await start.value
      XCTAssertEqual(lifecycle.state, .idle)
      XCTAssertNil(lifecycle.failure)
      let next = Task { try await lifecycle.start() }
      try await wait { factory.controllers.count == 2 && lifecycle.state == .starting }
      controller.callbacks.event(controller, .playbackEnded)
      XCTAssertEqual(lifecycle.state, .starting)
      let successor = factory.controllers[1]
      successor.didStart()
      try await next.value
      successor.didStop()
    }
  }
  /// EOF retires the controller without closing the automatic episode, so preparing again
  /// for a replay arms the new controller from the app's unchanged policy.
  func testPreparationAfterPlaybackEndRearmsAutomaticPolicy() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let first = factory.controllers[0]
    XCTAssertTrue(first.automaticStartEnabled)
    first.callbacks.event(first, .playbackEnded)
    try await wait { lifecycle.state == .idle }
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let second = factory.controllers[1]
    XCTAssertTrue(second.automaticStartEnabled)
    second.callbacks.event(second, .willStart)
    second.didStart()
    try await wait { lifecycle.state == .active }
    XCTAssertEqual(second.stops, 0)
    second.didStop(.closed)
    try await wait { lifecycle.state == .ready }
    XCTAssertFalse(second.automaticStartEnabled, "the OS close still ends the episode")
    try await lifecycle.prepare()
    XCTAssertFalse(second.automaticStartEnabled)
  }
  func testPlaybackEndInsideFactoryNeverStartsControllerOrFails() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, timeout: .milliseconds(100)) {
      callbacks in
      let controller = factory.make(callbacks)
      callbacks.event(controller, .playbackEnded)
      return controller
    }
    do {
      try await lifecycle.start()
      XCTFail("Ended preparation must not start PiP")
    } catch { XCTAssertEqual(error as? PictureInPictureFailure, .cancelled) }
    await lifecycle.stop()
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertNil(lifecycle.failure)
    XCTAssertEqual(factory.controllers[0].starts, 0)
    XCTAssertTrue(factory.controllers[0].retired)
  }
}

extension PictureInPictureTests {
  func testPlaybackEndWhileWaitingForPossibilityDoesNotWaitForNativeStop() async throws {
    let factory = FakePictureInPictureFactory()
    factory.possible = false
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let start = Task { try await lifecycle.start() }
    try await wait { factory.controllers.count == 1 }
    let controller = factory.controllers[0]
    XCTAssertEqual(lifecycle.state, .ready)
    controller.callbacks.event(controller, .playbackEnded)
    await lifecycle.stop()
    _ = try? await start.value
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertNil(lifecycle.failure)
    XCTAssertEqual(controller.starts, 0)
    XCTAssertEqual(controller.stops, 1)
    XCTAssertTrue(controller.retired)
  }
  func testOnlyPlaybackEndMarksSnapshotEnded() async throws {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    inputAssertFalse(await session.pictureInPicturePlaybackSnapshot().ended)
    try await session.play()
    await session.pause()
    inputAssertFalse(await session.pictureInPicturePlaybackSnapshot().ended)
    _ = await session.receive(.ended(generation: await session.generation))
    inputAssertFalse(await session.pictureInPicturePlaybackSnapshot().ended)
    try await session.play()
    inputAssertEqual(await session.state, .ended)
    let ended = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertTrue(ended.coherent)
    XCTAssertTrue(ended.ended)
    XCTAssertTrue(ended.hasSource)
    await session.stop()
    inputAssertFalse(await session.pictureInPicturePlaybackSnapshot().ended)
  }
}

extension PictureInPictureTests {
  func testPlaybackEndBeforeFactoryErrorRemainsNormalStop() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true) { callbacks in
      let controller = factory.make(callbacks)
      callbacks.event(controller, .playbackEnded)
      throw PictureInPictureFailure.cancelled
    }
    _ = try? await lifecycle.start()
    await lifecycle.stop()
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertNil(lifecycle.failure)
  }
  func testPlaybackEndDuringNativeStartFailureRemainsNormalStop() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    let start = Task { try await lifecycle.start() }
    try await wait { lifecycle.state == .starting }
    let controller = factory.controllers[0]
    controller.callbacks.event(controller, .playbackEnded)
    try await wait { controller.stops == 1 }
    controller.fail()
    _ = try? await start.value
    await lifecycle.stop()
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertNil(lifecycle.failure)
  }
}

extension PictureInPictureTests {
  func testPreparationDoesNotStartAndStopPreservesBinding() async throws {
    let factory = FakePictureInPictureFactory()
    factory.possible = false
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    XCTAssertEqual(lifecycle.state, .idle)
    try await lifecycle.prepare()
    XCTAssertEqual(lifecycle.state, .ready)
    XCTAssertFalse(lifecycle.isPossible)
    XCTAssertEqual(factory.controllers[0].starts, 0)
    await lifecycle.stop()
    XCTAssertEqual(lifecycle.state, .ready)
    XCTAssertFalse(factory.controllers[0].invalidated)
    await lifecycle.invalidate()
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertTrue(factory.controllers[0].retired)
  }
  func testPreparedAutomaticStartAcceptsOSCallbacksAndStopDisarmsEpisode() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let controller = factory.controllers[0]
    controller.callbacks.event(controller, .willStart)
    XCTAssertEqual(lifecycle.state, .starting)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .active)
    XCTAssertEqual(controller.starts, 0, "OS start must not issue a manual request")
    controller.didStop()
    XCTAssertEqual(lifecycle.state, .ready)
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    XCTAssertFalse(controller.automaticStartEnabled)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .ready, "An unchanged policy must not rearm after stop")
    lifecycle.automaticallyStartsFromInline = false
    lifecycle.automaticallyStartsFromInline = true
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .active)
    await lifecycle.invalidate()
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .idle)
  }
  func testPossibleUpdatesWithoutChangingPreparedState() async throws {
    let factory = FakePictureInPictureFactory()
    factory.possible = false
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    try await lifecycle.prepare()
    var updates = lifecycle.updates().makeAsyncIterator()
    let initial = await updates.next()
    XCTAssertEqual(initial?.isPossible, false)
    factory.controllers[0].possible = true
    factory.controllers[0].callbacks.event(factory.controllers[0], .possibleChanged)
    let changed = await updates.next()
    XCTAssertEqual(changed?.state, .ready)
    XCTAssertEqual(changed?.isPossible, true)
    await lifecycle.invalidate()
  }
}

extension PictureInPictureTests {
  func testPrepareTimeoutReturnsBeforeNoncooperativeFactoryAndRetiresLateController() async throws {
    let factory = FakePictureInPictureFactory()
    let gate = PictureInPicturePreparationGate()
    let lifecycle = PictureInPictureLifecycle(supported: true, timeout: .milliseconds(10)) {
      callbacks in
      await gate.wait()
      return factory.make(callbacks)
    }
    let preparation = Task { try await lifecycle.prepare() }
    try await wait { gate.entered }
    // The 10 ms timer must fail preparation while the factory is still
    // blocked; wait for it instead of assuming when the scheduler runs it.
    try await wait { lifecycle.state == .failed }
    // Opening the factory later must retire rather than publish ready.
    gate.open()
    do {
      try await preparation.value
      XCTFail("Timed out prepare succeeded")
    } catch { XCTAssertEqual(error as? PictureInPictureFailure, .timeout) }
    try await wait { factory.controllers.first?.retired == true }
    XCTAssertEqual(lifecycle.state, .failed)
  }
}

extension PictureInPictureTests {
  func testRestoreResumesInlineBeforeNativeCompletionWithoutWaitingForStop() async {
    var current = true
    var order: [String] = []
    var completions: [Bool] = []
    let completion = PictureInPictureCompletion {
      completions.append($0)
      order.append("completion")
    }
    await PictureInPictureRestoreBarrier.complete(
      completion,
      isCurrent: { current },
      restore: {
        order.append("layout")
        return true
      },
      resumeInline: {
        order.append("inline")
        return true
      })
    XCTAssertEqual(order, ["layout", "inline", "completion"])
    XCTAssertEqual(completions, [true])
    current = false
    completion.finish(false)
    XCTAssertEqual(completions, [true])
  }
  func testRestoreTimeoutOrSourceChangeNeverResumesInline() async throws {
    for timeout in [false, true] {
      let gate = PictureInPicturePreparationGate()
      var current = true
      var resumes = 0
      var completions: [Bool] = []
      let once = PictureInPictureCompletion(timeout: timeout ? .milliseconds(10) : .seconds(1)) {
        completions.append($0)
      }
      let restore = Task {
        await PictureInPictureRestoreBarrier.complete(
          once, isCurrent: { current },
          restore: {
            await gate.wait()
            return true
          },
          resumeInline: {
            resumes += 1
            return true
          })
      }
      try await wait { gate.entered }
      if timeout { try await Task.sleep(for: .milliseconds(30)) } else { current = false }
      gate.open()
      await restore.value
      XCTAssertEqual(resumes, 0)
      XCTAssertEqual(completions, [false])
    }
  }
}

extension PictureInPictureTests {
  func testSourceInvalidationDisarmsPreparedControllerAndRejectsLateAutomaticStart() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let controller = factory.controllers[0]
    controller.callbacks.event(controller, .sourceInvalidated)
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertFalse(lifecycle.isPossible)
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .idle)
    XCTAssertEqual(controller.starts, 0)
    XCTAssertTrue(controller.invalidated)
    await lifecycle.invalidate()
  }
}

extension PictureInPictureTests {
  func testRestoredInlinePreservesAutomaticPermissionForSecondHome() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let controller = factory.controllers[0]
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    controller.didStop(.returnedInline)
    XCTAssertEqual(lifecycle.state, .ready)
    XCTAssertTrue(controller.automaticStartEnabled)
    controller.didStop()
    XCTAssertTrue(
      controller.automaticStartEnabled,
      "Duplicate terminal callback must not disarm restored inline")
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .active)
    await lifecycle.invalidate()
  }

  func testDisabledOrExplicitStopCannotRearmAfterInlineRestore() async throws {
    for explicitStop in [false, true] {
      let factory = FakePictureInPictureFactory()
      let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
      lifecycle.automaticallyStartsFromInline = true
      try await lifecycle.prepare()
      let controller = factory.controllers[0]
      controller.callbacks.event(controller, .willStart)
      controller.didStart()
      if explicitStop {
        let stop = Task { await lifecycle.stop() }
        try await wait { lifecycle.state == .stopping }
        controller.didStop(.returnedInline)
        await stop.value
      } else {
        lifecycle.automaticallyStartsFromInline = false
        controller.didStop(.returnedInline)
      }
      XCTAssertFalse(controller.automaticStartEnabled)
      controller.callbacks.event(controller, .willStart)
      controller.didStart()
      XCTAssertEqual(lifecycle.state, .ready)
      await lifecycle.invalidate()
    }
  }

  func testAutomaticFailureStaysDisarmedOnForegroundPreparation() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    factory.controllers[0].fail()
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let next = factory.controllers[1]
    XCTAssertFalse(next.automaticStartEnabled)
    next.callbacks.event(next, .willStart)
    next.didStart()
    XCTAssertEqual(lifecycle.state, .ready)
    await lifecycle.invalidate()
  }
}

extension PictureInPictureTests {
  func testVisibleAppIconReturnWithoutNativeRestorationKeepsSecondHomeAutomatic() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    lifecycle.inlinePresentationVisible = false
    try await lifecycle.prepare()
    let controller = factory.controllers[0]
    XCTAssertFalse(controller.callbacks.isInlinePresentationVisible())
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    var episode = PictureInPictureEpisode()
    episode.begin()

    lifecycle.inlinePresentationVisible = true
    let outcome = try XCTUnwrap(
      episode.finish(
        returningToVisibleInline: controller.callbacks.isInlinePresentationVisible()))
    controller.didStop(outcome)
    XCTAssertEqual(lifecycle.state, .ready)
    XCTAssertTrue(controller.automaticStartEnabled)
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .active)
    await lifecycle.invalidate()
  }

  func testBackgroundCloseWithoutNativeRestorationStaysDisarmed() async throws {
    let factory = FakePictureInPictureFactory()
    let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
    lifecycle.automaticallyStartsFromInline = true
    try await lifecycle.prepare()
    let controller = factory.controllers[0]
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    var episode = PictureInPictureEpisode()
    episode.begin()
    lifecycle.inlinePresentationVisible = false
    let outcome = try XCTUnwrap(
      episode.finish(
        returningToVisibleInline: controller.callbacks.isInlinePresentationVisible()))
    controller.didStop(outcome)
    XCTAssertFalse(controller.automaticStartEnabled)
    lifecycle.automaticallyStartsFromInline = true
    controller.callbacks.event(controller, .willStart)
    controller.didStart()
    XCTAssertEqual(lifecycle.state, .ready)
    await lifecycle.invalidate()
  }

  func testVisibleInlineReturnCannotRearmDisabledOrExplicitlyStoppedEpisode() async throws {
    for explicitStop in [false, true] {
      let factory = FakePictureInPictureFactory()
      let lifecycle = PictureInPictureLifecycle(supported: true, factory: { factory.make($0) })
      lifecycle.automaticallyStartsFromInline = true
      try await lifecycle.prepare()
      let controller = factory.controllers[0]
      controller.callbacks.event(controller, .willStart)
      controller.didStart()
      var episode = PictureInPictureEpisode()
      episode.begin()
      lifecycle.inlinePresentationVisible = true
      if explicitStop {
        let stop = Task { await lifecycle.stop() }
        try await wait { lifecycle.state == .stopping }
        controller.didStop(try XCTUnwrap(episode.finish(returningToVisibleInline: true)))
        await stop.value
      } else {
        lifecycle.automaticallyStartsFromInline = false
        controller.didStop(try XCTUnwrap(episode.finish(returningToVisibleInline: true)))
      }
      XCTAssertFalse(controller.automaticStartEnabled)
      controller.callbacks.event(controller, .willStart)
      controller.didStart()
      XCTAssertEqual(lifecycle.state, .ready)
      await lifecycle.invalidate()
    }
  }

  func testNativeEpisodeOutcomeIsConsumedOnceAndRejectsRetiredRestore() {
    var episode = PictureInPictureEpisode()
    let first = episode.begin()
    XCTAssertEqual(episode.begin(), first)
    episode.restoredInline(episode: first)
    XCTAssertEqual(episode.finish(), .returnedInline)
    XCTAssertNil(episode.finish())
    let second = episode.begin()
    XCTAssertNotEqual(second, first)
    episode.restoredInline(episode: first)
    XCTAssertEqual(episode.finish(), .closed)
    let third = episode.begin()
    episode.invalidate()
    episode.restoredInline(episode: third)
    XCTAssertNil(episode.finish(returningToVisibleInline: true))
  }

  func testExpiredNativeRestorationCannotMarkNextEpisodeRestored() async throws {
    var episode = PictureInPictureEpisode()
    let first = episode.begin()
    let gate = PictureInPicturePreparationGate()
    var results: [Bool] = []
    let once = PictureInPictureCompletion(timeout: .milliseconds(10)) { success in
      if success { episode.restoredInline(episode: first) }
      results.append(success)
    }
    let restore = Task {
      await PictureInPictureRestoreBarrier.complete(
        once,
        isCurrent: { episode.id == first },
        restore: {
          await gate.wait()
          return true
        },
        resumeInline: { true })
    }
    try await wait { gate.entered }
    try await wait { !results.isEmpty }
    XCTAssertEqual(episode.finish(), .closed)
    let second = episode.begin()
    gate.open()
    await restore.value
    XCTAssertEqual(results, [false])
    XCTAssertEqual(episode.id, second)
    XCTAssertEqual(episode.finish(), .closed)
  }
}
