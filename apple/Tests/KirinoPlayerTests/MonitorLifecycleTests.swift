// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

private final class MonitorGate: @unchecked Sendable {
  private let condition = NSCondition()
  private var released = false
  let entered: XCTestExpectation

  init(_ entered: XCTestExpectation) { self.entered = entered }
  func wait() {
    condition.lock()
    entered.fulfill()
    while !released { condition.wait() }
    condition.unlock()
  }
  func release() {
    condition.lock()
    released = true
    condition.broadcast()
    condition.unlock()
  }
}

final class MonitorLifecycleTests: XCTestCase, @unchecked Sendable {
  private weak var releasedSession: PlaybackSession?
  private func waitForSelection(_ session: PlaybackSession, revision: UInt64) async throws {
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.audioSelectionSnapshot.appliedRevision != revision,
      ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertEqual(await session.audioSelectionSnapshot.appliedRevision, revision)
  }

  private func audio(_ seconds: Int64, revision: UInt64 = 0) throws -> OwnedMedia {
    OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: seconds, timescale: 1)),
      kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024,
      audioRevision: revision)
  }

  private func waitForAudio(_ backend: FakeOutput, count: Int) async throws {
    let deadline = ContinuousClock.now + .seconds(1)
    while await backend.audioPTS.count < count, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertEqual(await backend.audioPTS.count, count)
  }

  func testAudioOnlySelectionFlushDoesNotLoseMonitor() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    worker.automaticallyAcknowledgeSelection = false
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try audio(10), generation: generation))
    try await session.play()
    try await waitForAudio(backend, count: 1)

    let gate = MonitorGate(expectation(description: "output actor held across selection flush"))
    defer { gate.release() }
    let heldOutput = Task { @OutputActor in gate.wait() }
    await fulfillment(of: [gate.entered], timeout: 1)
    let selection = Task { try await session.selectAudio(.automatic) }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.audioSelectionSnapshot.requestedRevision != 1,
      ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .pending)
    try await Task.sleep(for: .milliseconds(60))
    gate.release()
    await heldOutput.value
    try await selection.value
    // The acknowledgement remains pending after the flush, so an earlier in-flight pump
    // can finish before the monitor next sees the temporary absence of output.
    try await Task.sleep(for: .milliseconds(60))
    await OutputActor.run { backend.audioResult = .backpressure }
    _ = await session.receive(
      .audioSelection(
        TrackSelectionResult(
          sourceID: catalog.sourceID, requestRevision: 1, appliedRevision: 1,
          outputRevision: 1, appliedTrack: .fixture(100), availability: .available,
          reason: nil), generation: generation))
    _ = await session.receive(.media(try audio(11, revision: 1), generation: generation))
    inputAssertEqual(await backend.audioPTS.count, 1)
    await OutputActor.run { backend.audioResult = .accepted }
    try await waitForAudio(backend, count: 2)
    inputAssertEqual(await backend.audioPTS.last, CMTime(value: 11, timescale: 1))
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testSteadyPlaybackMonitorsAtFramePeriod() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try audio(10), generation: generation))
    try await session.play()
    try await waitForAudio(backend, count: 1)
    inputAssertEqual(await session.state, .playing)
    try await Task.sleep(for: .milliseconds(50))
    let limits = PlaybackLimits()
    let before = await backend.observePresentation(output: .normal).stamp.revision
    let start = ContinuousClock.now
    try await Task.sleep(for: .milliseconds(limits.steadyMonitorMilliseconds * 12))
    let elapsed = start.duration(to: .now).components
    let milliseconds =
      Double(elapsed.seconds) * 1000
      + Double(elapsed.attoseconds) / 1_000_000_000_000_000
    let after = await backend.observePresentation(output: .normal).stamp.revision
    XCTAssertGreaterThan(after - before, 3, "steady playback must keep observing output")
    XCTAssertLessThanOrEqual(
      after - before,
      UInt64(ceil(milliseconds / Double(limits.steadyMonitorMilliseconds))) + 2,
      "steady playback polled output faster than the frame period")
    await session.stop()
  }

  @OutputActor func testQueuedVideoRetriesAcrossMultipleWakesWithoutNewInput() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { FakeMediaWorker(kinds: [.video]) })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    func send(_ frame: Int64) async throws {
      let video = OwnedMedia(
        sample: try SyntheticSamples.video(at: CMTime(value: frame, timescale: 30)),
        kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288)
      _ = await session.receive(.media(video, generation: generation))
    }
    try await send(0)
    try await session.play()
    XCTAssertEqual(backend.videoPTS, [.zero])
    backend.videoResult = .backpressure
    try await send(1)
    let attempts = backend.normalVideoEnqueueAttempts
    let deadline = ContinuousClock.now + .seconds(1)
    while backend.normalVideoEnqueueAttempts < attempts + 3, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertGreaterThanOrEqual(backend.normalVideoEnqueueAttempts, attempts + 3)
    backend.videoResult = .accepted
    while backend.videoPTS.count < 2, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertEqual(backend.videoPTS, [.zero, CMTime(value: 1, timescale: 30)])
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testOnlySteadyPlaybackMayReuseTheDisplayedFrame() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try audio(10), generation: generation))
    try await session.play()
    try await waitForAudio(backend, count: 1)
    inputAssertEqual(await session.state, .playing)
    try await Task.sleep(for: .milliseconds(PlaybackLimits().steadyMonitorMilliseconds * 3))
    let observed = await backend.displayedReuse
    XCTAssertEqual(observed.first, .zero, "startup must observe the displayed frame exactly")
    XCTAssertEqual(observed.last, PlaybackLimits().steadyDisplayedReuse)
    _ = await session.observationPresentation()
    let receipt = await backend.displayedReuse.last
    XCTAssertEqual(
      receipt, PlaybackLimits().steadyDisplayedReuse,
      "a steady presented receipt may reuse the displayed frame")
    await session.pause()
    _ = await session.observationPresentation()
    let paused = await backend.displayedReuse.last
    XCTAssertEqual(paused, .zero, "a paused presented receipt observes exactly")
    await session.stop()
  }

  func testRetiredMonitorCannotCreateExtraRetriesAfterResume() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    try await session.play()

    let gate = MonitorGate(expectation(description: "old monitor waits for output actor"))
    defer { gate.release() }
    let heldOutput = Task { @OutputActor in gate.wait() }
    await fulfillment(of: [gate.entered], timeout: 1)
    try await Task.sleep(for: .milliseconds(30))
    let coalesced = expectation(description: "monitor already owns the pending pump")
    let probe = Task {
      _ = await session.pump()
      coalesced.fulfill()
    }
    await fulfillment(of: [coalesced], timeout: 1)
    let paused = Task { await session.pause() }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.state != .paused, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertEqual(await session.state, .paused)
    try await session.play()
    inputAssertEqual(await session.state, .playing)
    gate.release()
    await heldOutput.value
    await probe.value
    await paused.value
    try await Task.sleep(for: .milliseconds(30))
    try await session.selectAudio(.automatic)
    try await waitForSelection(session, revision: 1)

    let before = await backend.observePresentation(output: .normal).stamp.revision
    let interval = PlaybackLimits().monitorMilliseconds
    let start = ContinuousClock.now
    try await Task.sleep(for: .milliseconds(interval * 12))
    let elapsed = start.duration(to: .now).components
    let milliseconds =
      Double(elapsed.seconds) * 1000
      + Double(elapsed.attoseconds) / 1_000_000_000_000_000
    let after = await backend.observePresentation(output: .normal).stamp.revision
    XCTAssertGreaterThan(
      after - before, 3,
      "The current monitor must keep observing output after a retired task finishes")
    XCTAssertLessThanOrEqual(
      after - before, UInt64(ceil(milliseconds / Double(interval))) + 2,
      "A retired monitor must not create a second periodic output observer")
    let generation = await session.generation
    await OutputActor.run { backend.audioResult = .backpressure }
    _ = await session.receive(.media(try audio(10, revision: 1), generation: generation))
    await OutputActor.run { backend.audioResult = .accepted }
    try await waitForAudio(backend, count: 1)
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testPauseAndStopPreventRetriesUntilPlaybackResumes() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.audioResult = .backpressure
    }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try audio(10), generation: generation))
    try await session.play()
    await session.pause()
    await OutputActor.run { backend.audioResult = .accepted }
    try await Task.sleep(for: .milliseconds(30))
    let pausedRevision = await backend.observePresentation(output: .normal).stamp.revision
    try await Task.sleep(for: .milliseconds(60))
    inputAssertEqual(
      await backend.observePresentation(output: .normal).stamp.revision, pausedRevision + 1)
    inputAssertEqual(await backend.audioPTS.count, 0)
    try await session.play()
    try await waitForAudio(backend, count: 1)
    await OutputActor.run { backend.audioResult = .backpressure }
    _ = await session.receive(.media(try audio(11), generation: generation))
    await session.stop()
    await OutputActor.run { backend.audioResult = .accepted }
    try await Task.sleep(for: .milliseconds(60))
    inputAssertEqual(await backend.audioPTS.count, 1)
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testStoppedSessionIsReleasedAfterMonitorReplacement() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    var session: PlaybackSession? = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    releasedSession = session
    _ = try await session?.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    for _ in 0..<3 {
      try await session?.play()
      await session?.pause()
    }
    try await session?.play()
    try await session?.selectAudio(.disabled)
    try await session?.selectVideo(.disabled)
    await session?.stop()
    inputAssertEqual(await session?.activeWorkers, 0)
    session = nil
    let deadline = ContinuousClock.now + .seconds(1)
    while releasedSession != nil, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertNil(releasedSession, "Retired monitor tasks must release their session")
  }

  func testDisabledOutputsRemainIdleAndReenableRestartsRetries() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    try await session.play()
    try await session.selectVideo(.disabled)
    try await session.selectAudio(.disabled)
    try await waitForSelection(session, revision: 1)
    try await Task.sleep(for: .milliseconds(30))
    let disabledRevision = await backend.observePresentation(output: .normal).stamp.revision
    try await Task.sleep(for: .milliseconds(60))
    inputAssertEqual(
      await backend.observePresentation(output: .normal).stamp.revision, disabledRevision + 1)
    inputAssertEqual(await backend.rate, 0)
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(await backend.audioPTS.count, 0)
    try await session.selectAudio(.automatic)
    try await waitForSelection(session, revision: 2)
    await OutputActor.run { backend.audioResult = .backpressure }
    _ = await session.receive(.media(try audio(10, revision: 2), generation: generation))
    await OutputActor.run { backend.audioResult = .accepted }
    try await waitForAudio(backend, count: 1)
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }
}
