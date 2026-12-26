// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRPreserveDelayTests: XCTestCase, @unchecked Sendable {
  private func history(futureBytes: Int = 4 << 20) async throws -> DVRPlaybackHarness {
    let h = try await DVRPlaybackHarness(futureBytes: futureBytes)
    addTeardownBlock {
      await h.session.observeDVRReturn(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let snapshot = try await h.session.enterDVR(h.dvr)
    await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = { [weak backend] sample in
        guard let backend, backend.displayedSample == nil else { return }
        backend.displayedSample = sample
        backend.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
    }
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    return h
  }
  func testPreserveDelayKeepsPlayingWorkerAndResumesRollingAtOneX() async throws {
    let h = try await history()
    let before = await h.session.presentationInformation()
    let scope = await h.session.videoDiagnosticScope
    let input = await h.input.statistics()
    let readers = await h.dvr.status().readerCount
    let flushes = await OutputActor.run { (h.output.backend as! FakeOutput).physicalFlushCount }
    let result = try await h.session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(result.reason, .delayPreserved)
    XCTAssertEqual(result.requested, result.actual)
    let after = await h.session.presentationInformation()
    XCTAssertEqual(after.identity?.scope.sourceID, before.identity?.scope.sourceID)
    XCTAssertEqual(after.identity?.scope.generation, before.identity?.scope.generation)
    inputAssertEqual(await h.session.videoDiagnosticScope, scope)
    inputAssertEqual(await h.input.statistics().connectionRevision, input.connectionRevision)
    inputAssertEqual(await h.dvr.status().readerCount, readers)
    inputAssertEqual(
      await OutputActor.run { (h.output.backend as! FakeOutput).physicalFlushCount }, flushes)
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
    var progress = h.session.dvrReturnUpdates().makeAsyncIterator()
    let completed = await progress.next()
    XCTAssertEqual(completed?.phase, .completed)
    XCTAssertEqual(completed?.effectiveRate, 1)
    XCTAssertEqual(completed?.current, result.actual)
    let frames = await h.session.observation().videoFrames
    await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = { [weak backend] sample in
        backend?.displayedSample = sample
        backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
      backend.currentTime = CMTimeAdd(backend.currentTime, CMTime(value: 1, timescale: 10))
    }
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 90000))
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.observation().videoFrames <= frames, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertTrue(await h.session.observation().videoFrames > frames)
    inputAssertEqual(await h.session.generation, scope.generation)
    await h.session.pause()
    await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = { [weak backend] sample in
        guard let backend, backend.displayedSample == nil else { return }
        backend.displayedSample = sample
        backend.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
    }
    _ = try await h.session.playDVR(h.dvr, at: try XCTUnwrap(result.actual))
    // The first picture can be on screen just before the output starts running.
    let resumed = ContinuousClock.now + .seconds(3)
    while await OutputActor.run({ (h.output.backend as! FakeOutput).rate }) != 1,
      ContinuousClock.now < resumed
    { await Task.yield() }
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1)
    XCTAssertEqual(h.server.requests.count, 1)
  }
  func testPreserveDelayResumesPausedHistoryFromPresentedPosition() async throws {
    let h = try await history()
    await h.session.pause()
    let proof = try await h.session.presentedDVRSourcePosition()
    let frozen = try await h.dvr.resolvePresentedPosition(proof)
    let returned = try await h.session.returnToLive(mode: .preserveDelay)
    let actual = try XCTUnwrap(returned.actual)
    let difference = abs(actual.time.cmTime.seconds - frozen.time.cmTime.seconds)
    print(
      "Preserve paused frozen=\(frozen.time.value)/\(frozen.time.timescale) returned=\(actual.time.value)/\(actual.time.timescale) difference=\(difference)"
    )
    XCTAssertLessThan(difference, 0.1)
    inputAssertEqual(await h.session.state, .playing)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
    XCTAssertEqual(h.server.requests.count, 1)
  }
  func testPreserveDelayAcceptsUsablePresentationWhileBuffering() async throws {
    let h = try await history()
    await OutputActor.run {
      (h.output.backend as! FakeOutput).currentTime = CMTime(value: 100, timescale: 1)
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .buffering, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .buffering)
    let returned = try await h.session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(returned.reason, .delayPreserved)
    var updates = h.session.dvrReturnUpdates().makeAsyncIterator()
    let progress = await updates.next()
    XCTAssertEqual(progress?.phase, .completed)
    XCTAssertEqual(progress?.effectiveRate, 0)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
  }
  func testPreserveDelayRejectsSealedFinishedAndInactiveCaptureWithoutMutation() async throws {
    for sealed in [true, false] {
      let h = try await history(futureBytes: sealed ? 0 : 4 << 20)
      if !sealed { _ = try await h.dvr.finish() }
      let before = await h.dvr.status()
      do {
        _ = try await h.session.returnToLive(mode: .preserveDelay)
        XCTFail("inactive history admitted")
      } catch PlaybackFailure.dvr(let failure) {
        XCTAssertEqual(failure.context.operation, .returnToLive)
        XCTAssertEqual(failure.context.status?.dvrID, before.dvrID)
        if sealed {
          XCTAssertEqual(failure.context.cause, .native(status: 0, reason: .futureLimit))
        } else {
          XCTAssertEqual(failure.context.cause, .precondition(.notReceiving))
        }
      }
      let after = await h.dvr.status()
      XCTAssertEqual(after.dvrID, before.dvrID)
      XCTAssertEqual(after.window, before.window)
      XCTAssertEqual(after.receptionID, before.receptionID)
      XCTAssertEqual(after.captureActive, before.captureActive)
      XCTAssertEqual(h.server.requests.count, 1)
    }
  }
  func testPreserveDelayIsIdempotentAndRawLiveIsAlreadyLive() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let result = try await h.session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(result.reason, .alreadyLive)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
    let delayed = try await history()
    _ = try await delayed.session.returnToLive(mode: .preserveDelay)
    let repeated = try await delayed.session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(repeated.reason, .delayPreserved)
    inputAssertEqual(try await delayed.dvr.snapshot().window, .rolling)
    XCTAssertEqual(delayed.server.requests.count, 1)
  }
  func testCancellationBeforeCommitKeepsFixedWindow() async throws {
    try await interruption(.cancel, afterCommit: false)
  }
  func testCancellationAfterCommitKeepsDelayedSuccess() async throws {
    try await interruption(.cancel, afterCommit: true)
  }
  func testNewSeekPreventsObsoleteWindowRelease() async throws {
    try await interruption(.seek, afterCommit: false)
  }
  func testNewEntryPreventsObsoleteWindowRelease() async throws {
    try await interruption(.entry, afterCommit: false)
  }
  func testStopPreventsObsoleteCommit() async throws {
    try await interruption(.stop, afterCommit: false)
  }
  func testImmediateReturnSupersedesPreserve() async throws {
    try await interruption(.immediate, afterCommit: false)
  }
  func testNewSeekAfterCommitOwnsStateAndProgress() async throws {
    try await interruption(.seek, afterCommit: true)
  }
  private enum Interruption { case cancel, seek, entry, stop, immediate }
  private func interruption(_ action: Interruption, afterCommit: Bool) async throws {
    let h = try await history()
    let gate = DVRReturnTestCheckpoint()
    await h.session.observeDVRReturn { stage in
      if stage == (afterCommit ? .committed : .prepared) { await gate.park() }
    }
    let returning = Task { try await h.session.returnToLive(mode: .preserveDelay) }
    let parked = await gate.waitUntilParked()
    XCTAssertTrue(parked)
    let snapshot = try await h.dvr.snapshot()
    let target = try XCTUnwrap(snapshot.ranges.first?.begin)
    let feeding = Task {
      for tick in [20, 40, 60] {
        try? await Task.sleep(for: .milliseconds(100))
        h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: UInt64(tick) * 90000))
      }
    }
    defer { feeding.cancel() }
    switch action {
    case .cancel: returning.cancel()
    case .seek: _ = try await h.session.seekDVR(to: target)
    case .entry: _ = try? await h.session.enterDVR(h.dvr)
    case .stop: await h.session.stop()
    case .immediate: _ = try await h.session.returnToLive(mode: .immediate)
    }
    let newer = await h.session.videoDiagnosticScope
    let newerWindow = await h.dvr.status().window
    let rate = await OutputActor.run { (h.output.backend as! FakeOutput).rate }
    var beforeUpdates = h.session.dvrReturnUpdates().makeAsyncIterator()
    let newestProgress = await beforeUpdates.next()
    await gate.release()
    do {
      let result = try await returning.value
      XCTAssertTrue(afterCommit && action == .cancel)
      XCTAssertEqual(result.reason, .delayPreserved)
    } catch PlaybackFailure.dvr(let failure) {
      XCTAssertFalse(afterCommit && action == .cancel)
      XCTAssertEqual(failure.kind, .cancelled)
    }
    inputAssertEqual(await h.session.videoDiagnosticScope, newer)
    if action != .cancel {
      inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, rate)
      var afterUpdates = h.session.dvrReturnUpdates().makeAsyncIterator()
      let afterProgress = await afterUpdates.next()
      XCTAssertEqual(afterProgress?.operationID, newestProgress?.operationID)
      XCTAssertEqual(afterProgress?.phase, newestProgress?.phase)
    }
    if (action == .seek && !afterCommit) || (action == .cancel && !afterCommit) {
      inputAssertEqual(try await h.dvr.snapshot().window, .active)
    }
    if action == .entry { inputAssertEqual(await h.dvr.status().window, newerWindow) }
    if afterCommit { inputAssertEqual(await h.dvr.status().window, newerWindow) }
    if action == .stop { inputAssertEqual(await h.session.state, .idle) }
  }
  func testCommitGateCancellationAndSuccessfulCommitAreTerminal() throws {
    let cancelled = DVRReturnCommitGate()
    cancelled.invalidate()
    XCTAssertThrowsError(try cancelled.commit { XCTFail("cancelled mutation") })
    let committed = DVRReturnCommitGate()
    var mutations = 0
    try committed.commit { mutations += 1 }
    committed.invalidate()
    XCTAssertThrowsError(try committed.commit { mutations += 1 })
    XCTAssertEqual(mutations, 1)
  }
  func testStaleDVRIdentityCannotReleaseCurrentWindow() async throws {
    let h = try await history()
    let snapshot = try await h.dvr.snapshot()
    let payload = try await h.dvr.playbackSource(at: try XCTUnwrap(snapshot.ranges.first?.begin))
    do {
      try await h.dvr.resumeRollingPreservingDelay(
        expectedScope: payload.scope,
        expectedDVRID: payload.requested.native.dvr_id + 1, expectedReception: payload.reception,
        gate: DVRReturnCommitGate())
      XCTFail("stale DVR identity released the window")
    } catch let failure as DVRFailure { XCTAssertEqual(failure.kind, .cancelled) }
    inputAssertEqual(try await h.dvr.snapshot().window, .active)
  }
  func testCancelledPreserveCannotReleaseANewerFixedWindow() async throws {
    let h = try await history()
    let checkpoint = DVRReturnTestCheckpoint()
    await h.session.observeDVRReturn { if $0 == .prepared { await checkpoint.park() } }
    let returning = Task { try await h.session.returnToLive(mode: .preserveDelay) }
    inputAssertTrue(await checkpoint.waitUntilParked())
    await h.session.pause()
    let candidate = await h.dvr.native
    let scope = try XCTUnwrap(candidate)
    let snapshot = try await h.dvr.snapshot()
    var position = try XCTUnwrap(snapshot.ranges.first?.begin).native
    XCTAssertEqual(kirino_dvr_resume_rolling(scope.handle, nil), KIRINO_OK)
    var newer = KirinoDVRWindowResult()
    XCTAssertEqual(dvrEnterWindow(scope.handle, &position, &newer), KIRINO_OK)
    await checkpoint.release()
    do {
      _ = try await returning.value
      XCTFail("obsolete preserve completed")
    } catch PlaybackFailure.dvr(let failure) { XCTAssertEqual(failure.kind, .cancelled) }
    let after = scope.statusValue().window
    XCTAssertEqual(after.state, KIRINO_DVR_ACTIVE)
    XCTAssertEqual(after.begin_offset, newer.begin_offset)
    XCTAssertEqual(after.limit_offset, newer.limit_offset)
    inputAssertEqual(await h.session.state, .paused)
  }
  func testPreserveSupersedesRealTwoXCatchUpWithoutRestoringItsRate() async throws {
    let h = try await history()
    let catchingUp = Task { try await h.session.returnToLive(mode: .catchUp(rate: 2)) }
    let deadline = ContinuousClock.now + .seconds(3)
    while await OutputActor.run({ (h.output.backend as! FakeOutput).rate }) != 2,
      ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 2)
    let preserved = try await h.session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(preserved.reason, .delayPreserved)
    do {
      _ = try await catchingUp.value
      XCTFail("superseded catch-up completed")
    } catch PlaybackFailure.dvr(let failure) { XCTAssertEqual(failure.kind, .cancelled) }
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1)
    var progress = h.session.dvrReturnUpdates().makeAsyncIterator()
    let completed = await progress.next()
    XCTAssertEqual(completed?.mode, .preserveDelay)
    XCTAssertEqual(completed?.phase, .completed)
    XCTAssertEqual(completed?.effectiveRate, 1)
  }
  func testDelayedRollingEvictionStaysBoundedAndAllowsManualImmediateReturn() async throws {
    let h = try await history(futureBytes: 128 << 10)
    _ = try await h.session.returnToLive(mode: .preserveDelay)
    let before = try await h.dvr.snapshot()
    var counters: [UInt16: UInt8] = [:]
    for at in stride(from: 0, through: h.data.count - 188, by: 188) {
      counters[UInt16(h.data[at + 1] & 31) << 8 | UInt16(h.data[at + 2])] = h.data[at + 3] & 15
    }
    for n in 1...12 {
      var data = dvrShiftedTimestamps(h.data, ticks: UInt64(n) * 90000)
      for at in stride(from: 0, through: data.count - 188, by: 188) {
        let pid = UInt16(data[at + 1] & 31) << 8 | UInt16(data[at + 2])
        var counter = counters[pid] ?? (data[at + 3] & 15)
        if data[at + 3] & 0x10 != 0 { counter = (counter + 1) & 15 }
        data[at + 3] = (data[at + 3] & 0xf0) | counter
        counters[pid] = counter
      }
      let expected = try await h.dvr.snapshot().retainedEnd + UInt64(data.count)
      h.server.sendLive(data)
      let deadline = ContinuousClock.now + .seconds(2)
      while try await h.dvr.snapshot().retainedEnd < expected, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(2))
      }
    }
    let after = try await h.dvr.snapshot()
    XCTAssertGreaterThan(after.retainedBegin, before.retainedEnd)
    XCTAssertLessThanOrEqual(
      after.retainedEnd - after.retainedBegin, UInt64(h.data.count + 188 + (128 << 10)))
    inputAssertTrue(await h.dvr.status().memory.usedBytes <= 64 << 20)
    XCTAssertEqual(after.window, .rolling)
    await OutputActor.run {
      (h.output.backend as! FakeOutput).currentTime = CMTime(value: 100, timescale: 1)
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .failed, await h.session.state != .ended,
      ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    let endedState = await h.session.state
    let report = await h.session.failureReport
    XCTAssertEqual(endedState, .failed)
    guard case .dvr(let failure) = try XCTUnwrap(report).failure else {
      return XCTFail("Expected typed DVR eviction")
    }
    print("Preserve eviction failure=\(String(reflecting: failure.context))")
    XCTAssertEqual(failure.context.operation, .reader)
    XCTAssertEqual(failure.context.stage, .readerRead)
    XCTAssertEqual(
      failure.context.cause,
      .native(
        status: Int32(KIRINO_NO_MEMORY.rawValue), reason: DVRReason(KIRINO_DVR_POSITION_EVICTED)))
    XCTAssertEqual(h.server.requests.count, 1)
    let returning = Task { try await h.session.returnToLive(mode: .immediate) }
    let feeding = Task {
      for tick in [20, 40, 60] {
        try? await Task.sleep(for: .milliseconds(100))
        h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: UInt64(tick) * 90000))
      }
    }
    defer { feeding.cancel() }
    let returned = try await returning.value
    XCTAssertEqual(returned.reason, .jumped)
    inputAssertTrue(await h.session.state != .failed)
    XCTAssertEqual(h.server.requests.count, 1)
  }
}

private actor DVRReturnTestCheckpoint {
  private var parked = false
  private var continuation: CheckedContinuation<Void, Never>?
  func park() async {
    parked = true
    await withCheckedContinuation { continuation = $0 }
  }
  func waitUntilParked() async -> Bool {
    let deadline = ContinuousClock.now + .seconds(3)
    while !parked, ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
    return parked
  }
  func release() {
    continuation?.resume()
    continuation = nil
  }
}
