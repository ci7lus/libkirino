// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVREntryFailureTests: XCTestCase, @unchecked Sendable {
  func testEnterDVRQuotaFailureRestoresPlayingAndRolling() async throws {
    try await checkFailure(future: 4 << 20)
  }
  func testZeroFutureEntryFailureKeepsCaptureAndBinding() async throws {
    try await checkFailure(future: 0)
  }
  func testReaderQuotaFailureRestoresPlayingAndRolling() async throws {
    try await checkFailure(future: 0, readerBytes: 1)
  }
  func testSwiftSnapshotCopyFailureKeepsRollingAndCapture() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.observeDVREntry(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    await h.session.pause()
    let held = try await h.dvr.snapshot()
    let candidate = await h.dvr.native
    let scope = try XCTUnwrap(candidate)
    let used = scope.statusValue().memory.reserved_bytes
    var position = try XCTUnwrap(held.ranges.first?.begin).native
    var ticket: OpaquePointer?
    XCTAssertEqual(kirino_dvr_entry_prepare(scope.handle, &position, &ticket, nil), KIRINO_OK)
    let admission = scope.statusValue().memory.reserved_bytes - used
    let count = kirino_dvr_snapshot_view(kirino_dvr_entry_view(ticket)!.pointee.snapshot)!.pointee
      .range_count
    kirino_dvr_entry_release(ticket)
    var zero: NativeDVRBytes? = try scope.reserve(0, operation: .reserve, stage: .reserve)
    let overhead = scope.statusValue().memory.reserved_bytes - used
    zero = nil
    let copy = UInt64(count * MemoryLayout<DVRRange>.stride) + overhead
    let blocker = try scope.reserve(
      (64 << 20) - Int(used + admission + copy + overhead) + 1, operation: .reserve, stage: .reserve
    )
    do {
      _ = try await h.session.enterDVR(h.dvr)
      XCTFail("copy should exceed parent budget")
    } catch PlaybackFailure.dvr(let failure) {
      XCTAssertEqual(failure.context.stage, .snapshotCopy)
      XCTAssertEqual(failure.kind, .limit)
    }
    inputAssertEqual(await h.dvr.status().window, .rolling)
    inputAssertTrue(await h.dvr.status().captureActive)
    inputAssertEqual(await h.session.state, .paused)
    withExtendedLifetime((zero, blocker, held)) {}
  }
  func testPausedEntryFailureDoesNotStartPlayback() async throws {
    try await checkFailure(future: 0, paused: true)
  }
  func testEntryCancellationRestoresOwnedIntent() async throws {
    try await checkInterruption(.cancel)
  }
  func testStopDuringPreparedEntryNeverResumes() async throws {
    try await checkInterruption(.stop)
  }
  func testSourceReplacementDiscardsOldEntry() async throws {
    try await checkInterruption(.replace)
  }
  func testCancellationAfterCommitReturnsCommittedSuccess() async throws {
    try await checkInterruption(.cancelAfterCommit)
  }
  private enum Interruption { case cancel, stop, replace, cancelAfterCommit }
  private func checkInterruption(_ interruption: Interruption) async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.observeDVREntry(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let gate = DVREntryTestGate()
    await h.session.observeDVREntry { stage in
      if (interruption == .cancelAfterCommit && stage == .committed)
        || (interruption != .cancelAfterCommit && stage == .prepared)
      {
        await gate.park()
      }
    }
    let entering = Task { try await h.session.enterDVR(h.dvr) }
    let parked = await gate.waitUntilParked()
    XCTAssertTrue(parked, "entry did not reach checkpoint")
    if !parked { entering.cancel() }
    let replacementFeed = continuedInput(h)
    defer { replacementFeed.cancel() }
    switch interruption {
    case .cancel, .cancelAfterCommit: entering.cancel()
    case .stop: await h.session.stop()
    case .replace: _ = try await h.session.prepare(h.input)
    }
    await gate.release()
    do {
      let snapshot = try await entering.value
      XCTAssertEqual(interruption, .cancelAfterCommit)
      XCTAssertEqual(snapshot.window, .active)
    } catch {
      XCTAssertNotEqual(interruption, .cancelAfterCommit)
    }
    if interruption == .cancel { inputAssertEqual(await h.session.state, .playing) }
    if interruption == .stop { inputAssertEqual(await h.session.state, .idle) }
    if interruption == .replace { inputAssertEqual(await h.session.state, .ready) }
    if interruption != .cancelAfterCommit {
      inputAssertEqual(await h.dvr.status().window, .rolling)
    }
    inputAssertEqual(await h.dvr.status().readerCount, interruption == .cancelAfterCommit ? 1 : 0)
  }
  func testEntryRestorationFailurePreservesBothCauses() async throws {
    let h = try await DVRPlaybackHarness(snapshotBytes: 512)
    addTeardownBlock {
      await h.session.observeDVREntry(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let held = try await h.dvr.snapshot()
    await h.session.observeDVREntry { stage in
      if stage == .paused {
        await OutputActor.run { (h.output.backend as! FakeOutput).flushSucceeds = false }
      }
    }
    do {
      _ = try await h.session.enterDVR(h.dvr)
      XCTFail("entry should fail")
    } catch PlaybackFailure.dvr(let failure) {
      XCTAssertEqual(failure.kind, .limit)
      XCTAssertNotNil(failure.context.restorationFailure)
      XCTAssertEqual(failure.context.restorationFailure?.stage, .returnToLive)
    }
    withExtendedLifetime(held) {}
  }
  func testSuccessfulLiveReturnReleasesHistoryReader() async throws {
    try await checkSuccessfulReturn()
  }
  func testEnterReturnAndEnterAgainReopensAdmission() async throws {
    try await checkSuccessfulReturn()
  }
  private func checkSuccessfulReturn() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.observeDVREntry(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    _ = try await h.session.enterDVR(h.dvr)
    inputAssertEqual(await h.dvr.status().readerCount, 1)
    let feeding = continuedInput(h)
    defer { feeding.cancel() }
    _ = try await h.session.returnToLive()
    inputAssertEqual(await h.dvr.status().readerCount, 0)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 20 * 90000))
    let ready = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < ready {
      await Task.yield()
    }
    _ = try await h.session.enterDVR(h.dvr)
    inputAssertEqual(await h.dvr.status().window, .active)
  }
  private func continuedInput(_ h: DVRPlaybackHarness) -> Task<Void, Never> {
    Task {
      for tick in [20, 40, 60] {
        do { try await Task.sleep(for: .milliseconds(100)) } catch { return }
        h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: UInt64(tick) * 90000))
      }
    }
  }
  private func checkFailure(future: Int, paused: Bool = false, readerBytes: Int = 262144)
    async throws
  {
    let h = try await DVRPlaybackHarness(
      futureBytes: future, snapshotBytes: readerBytes == 1 ? 2 << 20 : 512, readerBytes: readerBytes
    )
    addTeardownBlock {
      await h.session.observeDVREntry(nil)
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    if paused { await h.session.pause() }
    let held = try await h.dvr.snapshot()
    let before = await h.dvr.status()
    let revision = await h.input.statistics().connectionRevision
    let feeding = continuedInput(h)
    defer { feeding.cancel() }
    do {
      _ = try await h.session.enterDVR(h.dvr)
      XCTFail("entry must reject retained snapshot quota")
    } catch PlaybackFailure.dvr(let failure) { XCTAssertEqual(failure.kind, .limit) }
    let status = await h.dvr.status()
    XCTAssertEqual(status.window, .rolling)
    XCTAssertTrue(status.captureActive)
    XCTAssertEqual(status.dvrID, before.dvrID)
    XCTAssertEqual(status.receptionID, before.receptionID)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    inputAssertEqual(await h.session.state, paused ? .paused : .playing)
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    defer { try? FileManager.default.removeItem(at: url) }
    let job = try await h.dvr.record(from: .liveEdge, to: url)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 80 * 90000))
    try await Task.sleep(for: .milliseconds(100))
    try await job.finish()
    let result = await job.result()
    XCTAssertGreaterThan(result.completePacketBytes, 0)
    XCTAssertEqual(result.completePacketBytes % 188, 0)
    withExtendedLifetime(held) {}
  }
}

private actor DVREntryTestGate {
  private var parked = false, released = false
  private var continuation: CheckedContinuation<Void, Never>?
  func park() async {
    guard !released else { return }
    parked = true
    await withCheckedContinuation { continuation = $0 }
  }
  func waitUntilParked() async -> Bool {
    let deadline = ContinuousClock.now + .seconds(3)
    while !parked, ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
    return parked
  }
  func release() {
    released = true
    continuation?.resume()
    continuation = nil
  }
}
