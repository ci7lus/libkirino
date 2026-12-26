// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRLiveReturnTests: XCTestCase, @unchecked Sendable {
  func testIndexCapacityEndsPlaybackAndPreservesExplicitLiveReturn() async throws {
    let h = try await DVRPlaybackHarness(indexEntries: 512)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    {
      await Task.yield()
    }
    _ = try await h.session.enterDVR(h.dvr)
    let candidate = await h.dvr.native
    let scope = try XCTUnwrap(candidate)
    var counters: [UInt16: UInt8] = [:]
    for at in stride(from: 0, through: h.data.count - 188, by: 188) {
      counters[UInt16(h.data[at + 1] & 31) << 8 | UInt16(h.data[at + 2])] = h.data[at + 3] & 15
    }
    for n in 1...20 {
      let state = scope.statusValue()
      if state.window.state == KIRINO_DVR_SEALED { break }
      var data = dvrShiftedTimestamps(h.data, ticks: UInt64(n) * 90000)
      for at in stride(from: 0, through: data.count - 188, by: 188) {
        let pid = UInt16(data[at + 1] & 31) << 8 | UInt16(data[at + 2])
        var counter = counters[pid] ?? (data[at + 3] & 15)
        if data[at + 3] & 0x10 != 0 { counter = (counter + 1) & 15 }
        data[at + 3] = (data[at + 3] & 0xf0) | counter
        counters[pid] = counter
      }
      h.server.sendLive(data)
      let received = ContinuousClock.now + .seconds(2)
      while scope.statusValue().window.accepted_end < state.window.accepted_end
        + UInt64(data.count),
        scope.statusValue().window.state != KIRINO_DVR_SEALED, ContinuousClock.now < received
      {
        try await Task.sleep(for: .milliseconds(1))
      }
      XCTAssertTrue(
        scope.statusValue().window.accepted_end >= state.window.accepted_end + UInt64(data.count)
          || scope.statusValue().window.state == KIRINO_DVR_SEALED)
    }
    let state = await h.dvr.status()
    XCTAssertEqual(state.window, .sealed)
    let snapshot = try await h.dvr.snapshot()
    let range = try XCTUnwrap(snapshot.ranges.first)
    let samplesBefore = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      return (backend.audioPTS.count, backend.videoPTS.count)
    }
    _ = try await h.session.seekDVR(to: range.begin)
    let ended = ContinuousClock.now + .seconds(5)
    while await h.session.state != .ended, await h.session.state != .failed,
      ContinuousClock.now < ended
    {
      await OutputActor.run {
        (h.output.backend as! FakeOutput).currentTime = CMTime(
          value: range.end.time.value + 90000, timescale: 90000)
      }
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .ended)
    inputAssertEqual(await h.session.pendingMediaBytes, 0)
    inputAssertTrue(await h.session.failureReport == nil)
    let samplesAfter = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      return (backend.audioPTS.count, backend.videoPTS.count)
    }
    XCTAssertGreaterThan(samplesAfter.0, samplesBefore.0)
    XCTAssertGreaterThan(samplesAfter.1, samplesBefore.1)
    inputAssertEqual(try await h.dvr.snapshot().window, .sealed)
    inputAssertTrue(await h.input.statistics().playbackReader == nil)
    guard case .capacityLimit(let resource) = state.lastHistoryEnd?.cause else {
      return XCTFail("Expected normal history capacity completion")
    }
    XCTAssertEqual(resource.kind, .index)
    XCTAssertEqual(resource.unit, .count)
    XCTAssertEqual(resource.requested, 1)
    XCTAssertEqual(resource.used, 512)
    XCTAssertEqual(resource.limit, 512)
    do {
      _ = try await h.session.returnToLive(mode: .catchUp(rate: 2))
      XCTFail("Sealed history accepted catch-up")
    } catch PlaybackFailure.dvr(let failure) {
      XCTAssertEqual(failure.kind, .limit)
      XCTAssertEqual(
        failure.context.cause,
        .native(status: Int32(KIRINO_LIMIT.rawValue), reason: DVRReason(KIRINO_DVR_LIMIT)))
      XCTAssertEqual(failure.context.resource, resource)
      XCTAssertEqual(failure.context.status?.dvrID, state.dvrID)
      XCTAssertEqual(failure.context.stage, .returnToLive)
    }
    let returning = Task { try await h.session.returnToLive(mode: .immediate) }
    let subscribed = ContinuousClock.now + .seconds(3)
    while await h.input.statistics().playbackReader == nil, ContinuousClock.now < subscribed {
      await Task.yield()
    }
    inputAssertTrue(await h.input.statistics().playbackReader != nil)
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 21 * 900000))
    let returned = try await returning.value
    XCTAssertEqual(returned.reason, .jumped)
    inputAssertEqual(await h.session.state, .playing)
    inputAssertTrue(await h.session.failureReport == nil)
    let resumed = await h.dvr.status()
    XCTAssertEqual(resumed.lastHistoryEnd, state.lastHistoryEnd)
  }
  func testCatchUpKeepsCurrentWorkerAndUsesPresentationInsteadOfEnqueue() async throws {
    try await checkCatchUp(outputFlush: false)
  }
  func testCatchUpReclaimsIndexBeforeTheFixedWindow() async throws {
    try await checkCatchUp(outputFlush: false, filledRollingIndex: true)
  }
  func testCatchUpSurvivesOutputFlushInSameNativeTimeline() async throws {
    try await checkCatchUp(outputFlush: true)
  }
  func testCatchUpSurvivesOutputFlushDuringRateApplication() async throws {
    try await checkCatchUp(outputFlush: true, flushOnRate: true)
  }
  func testCatchUpSurvivesDisplayTrailingTheClock() async throws {
    try await checkCatchUp(outputFlush: false, displayTrailsClock: true)
  }
  func testPreserveDelayAfterCatchUpAndExplicitHistorySeekIsNotAlreadyLive() async throws {
    try await checkCatchUp(outputFlush: false, seekAfterCompletion: true)
  }
  private func checkCatchUp(
    outputFlush: Bool, flushOnRate: Bool = false,
    displayTrailsClock: Bool = false, filledRollingIndex: Bool = false,
    seekAfterCompletion: Bool = false
  ) async throws {
    let h = try await DVRPlaybackHarness(indexEntries: filledRollingIndex ? 128 : 8192)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let ready = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < ready {
      await Task.yield()
    }
    var counters: [UInt16: UInt8] = [:]
    func nextChunk(_ iteration: UInt64) -> Data {
      var data = dvrShiftedTimestamps(h.data, ticks: iteration * 90000)
      for at in stride(from: 0, through: data.count - 188, by: 188) {
        let pid = UInt16(data[at + 1] & 31) << 8 | UInt16(data[at + 2])
        var counter = counters[pid] ?? (data[at + 3] & 15)
        if data[at + 3] & 0x10 != 0 { counter = (counter + 1) & 15 }
        data[at + 3] = (data[at + 3] & 0xf0) | counter
        counters[pid] = counter
      }
      return data
    }
    if filledRollingIndex {
      for at in stride(from: 0, through: h.data.count - 188, by: 188) {
        let pid = UInt16(h.data[at + 1] & 31) << 8 | UInt16(h.data[at + 2])
        counters[pid] = h.data[at + 3] & 15
      }
      var retained = try await h.dvr.snapshot().retainedEnd
      for iteration in 1...8 {
        let expected = retained + UInt64(h.data.count)
        h.server.sendLive(nextChunk(UInt64(iteration)))
        let deadline = ContinuousClock.now + .seconds(2)
        while retained < expected, ContinuousClock.now < deadline {
          try await Task.sleep(for: .milliseconds(1))
          retained = try await h.dvr.snapshot().retainedEnd
        }
        XCTAssertGreaterThanOrEqual(retained, expected)
      }
      let lastChunk = retained - UInt64(h.data.count)
      let deadline = ContinuousClock.now + .seconds(3)
      while ContinuousClock.now < deadline {
        if let proof = try? await h.session.presentedDVRSourcePosition(),
          proof.pesOffset >= lastChunk
        {
          break
        }
        try await Task.sleep(for: .milliseconds(5))
      }
      let proof = try await h.session.presentedDVRSourcePosition()
      XCTAssertGreaterThanOrEqual(proof.pesOffset, lastChunk)
    }
    let snapshot = try await h.session.enterDVR(h.dvr)
    let shelf = await OutputActor.run { DVRPresentationShelf() }
    await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = { [weak backend] sample in
        shelf.append(sample)
        if backend?.displayedSample == nil {
          backend?.displayedSample = sample
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
        }
      }
    }
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    let before = await h.session.presentationInformation()
    let epoch = await h.session.epoch
    if flushOnRate {
      await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        backend.onRate = { [weak backend] rate in
          guard rate == 2, let backend, !shelf.flushed else { return }
          shelf.flushed = true
          shelf.clear()
          backend.onEvent?(.automaticFlush(at: backend.currentTime))
        }
      }
    }
    let task = Task { try await h.session.returnToLive(mode: .catchUp(rate: 2)) }
    let accelerated = ContinuousClock.now + .seconds(2)
    while await OutputActor.run({ (h.output.backend as! FakeOutput).rate }) != 2,
      ContinuousClock.now < accelerated
    { try await Task.sleep(for: .milliseconds(5)) }
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 2)
    if filledRollingIndex {
      let expected = try await h.dvr.snapshot().retainedEnd + UInt64(h.data.count)
      h.server.sendLive(nextChunk(9))
      let deadline = ContinuousClock.now + .seconds(2)
      var snapshot = try await h.dvr.snapshot()
      while snapshot.retainedEnd < expected, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(1))
        snapshot = try await h.dvr.snapshot()
      }
      XCTAssertGreaterThanOrEqual(snapshot.retainedEnd, expected)
      XCTAssertEqual(snapshot.window, .active)
    }
    if outputFlush && !flushOnRate {
      await OutputActor.run {
        let backend = h.output.backend as! FakeOutput
        shelf.clear()
        backend.onEvent?(.automaticFlush(at: backend.currentTime))
      }
      let recovered = ContinuousClock.now + .seconds(1)
      while await h.session.epoch == epoch, ContinuousClock.now < recovered { await Task.yield() }
    }
    try await Task.sleep(for: .milliseconds(60))
    let parked = await h.session.presentationInformation()
    XCTAssertEqual(parked.position?.value, before.position?.value)
    inputAssertEqual(try await h.dvr.snapshot().window, .active)
    if displayTrailsClock {
      inputAssertTrue(
        await OutputActor.run { shelf.moveClockPastNext(on: h.output.backend as! FakeOutput) })
      try await Task.sleep(for: .milliseconds(100))
      await OutputActor.run { shelf.showTrailing(on: h.output.backend as! FakeOutput) }
      try await Task.sleep(for: .milliseconds(60))
    }
    let deadline = ContinuousClock.now + .seconds(5)
    while try await h.dvr.snapshot().window == .active, ContinuousClock.now < deadline {
      await OutputActor.run { shelf.displayNext(on: h.output.backend as! FakeOutput) }
      try await Task.sleep(for: .milliseconds(5))
    }
    if try await h.dvr.snapshot().window == .active { task.cancel() }
    let result = try await task.value
    XCTAssertEqual(result.reason, .caughtUp)
    XCTAssertEqual(result.mode, .catchUp(rate: 2))
    XCTAssertNotNil(result.actual)
    if outputFlush {
      inputAssertTrue(await h.session.epoch > epoch)
    } else {
      inputAssertEqual(await h.session.epoch, epoch)
    }
    XCTAssertEqual(h.server.requests.count, 1)
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
    let after = await h.session.presentationInformation()
    XCTAssertEqual(after.identity?.scope.generation, before.identity?.scope.generation)
    if seekAfterCompletion {
      let history = try await h.dvr.snapshot()
      _ = try await h.session.seekDVR(to: try XCTUnwrap(history.ranges.first?.begin))
      do {
        _ = try await h.session.returnToLive(mode: .preserveDelay)
        XCTFail("Explicit history selection must not retain the following-live marker")
      } catch PlaybackFailure.dvr(let failure) {
        XCTAssertEqual(failure.context.cause, .precondition(.unavailable))
      }
      inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
      let fixed = try await h.session.enterDVR(h.dvr)
      XCTAssertEqual(fixed.window, .active)
      let preserved = try await h.session.returnToLive(mode: .preserveDelay)
      XCTAssertEqual(preserved.reason, .delayPreserved)
      inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
    }
  }
  func testCatchingUpJudgesWaitingAudioAtItsOwnRate() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let shown = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < shown {
      await Task.yield()
    }
    let snapshot = try await h.session.enterDVR(h.dvr)
    // 300 ms of audio last 150 ms at double speed, too little to leave the renderer alone.
    let backend = await OutputActor.run {
      let backend = h.output.backend as! FakeOutput
      backend.onVideoSample = { [weak backend] sample in
        guard let backend, backend.displayedSample == nil else { return }
        backend.displayedSample = sample
        backend.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
      backend.maximumAudioLead = CMTime(value: 300, timescale: 1000)
      return backend
    }
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    let start = await backend.currentTime
    let task = Task { try await h.session.returnToLive(mode: .catchUp(rate: 2)) }
    let deadline = ContinuousClock.now + .seconds(2)
    while await backend.rate != 2, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await backend.rate, 2)
    try await Task.sleep(for: .milliseconds(150))
    let before = await backend.audioAttempts
    try await Task.sleep(for: .milliseconds(500))
    let attempts = await backend.audioAttempts - before
    inputAssertEqual(await backend.currentTime, start)
    inputAssertEqual(await backend.rate, 2)
    XCTAssertGreaterThan(attempts, 9, "the renderer runs dry before it is asked again")
    task.cancel()
    _ = try? await task.value
  }
  func testCancellationAndReplacementCannotRestoreOldRate() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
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
        if backend?.displayedSample == nil {
          backend?.displayedSample = sample
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
        }
      }
    }
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    let first = Task { try await h.session.returnToLive(mode: .catchUp(rate: 2)) }
    try await Task.sleep(for: .milliseconds(50))
    let second = Task { try await h.session.returnToLive(mode: .catchUp(rate: 1.5)) }
    do {
      _ = try await first.value
      XCTFail("replaced operation completed")
    } catch PlaybackFailure.dvr(let failure) { XCTAssertEqual(failure.kind, .cancelled) }
    try await Task.sleep(for: .milliseconds(50))
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1.5)
    second.cancel()
    do {
      _ = try await second.value
      XCTFail("cancelled operation completed")
    } catch PlaybackFailure.dvr(let failure) { XCTAssertEqual(failure.kind, .cancelled) }
    inputAssertEqual(await OutputActor.run { (h.output.backend as! FakeOutput).rate }, 1)
    XCTAssertEqual(h.server.requests.count, 1)
  }
  func testSealedDisablesCatchUpWhileRecordingKeepsReception() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
      try? FileManager.default.removeItem(at: url)
    }
    let job = try await h.dvr.record(from: .liveEdge, to: url)
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    _ = try await h.session.enterDVR(h.dvr)
    let before = await h.input.statistics()
    do {
      _ = try await h.session.returnToLive(mode: .catchUp(rate: 2))
      XCTFail("sealed catchUp")
    } catch PlaybackFailure.dvr(let failure) {
      XCTAssertEqual(failure.context.cause, .native(status: 0, reason: .futureLimit))
    }
    h.server.sendLive(h.data)
    try await Task.sleep(for: .milliseconds(50))
    inputAssertEqual(await h.input.statistics().connectionRevision, before.connectionRevision)
    inputAssertEqual(try await h.dvr.snapshot().window, .sealed)
    XCTAssertEqual(h.server.requests.count, 1)
    try await job.finish()
    let result = await job.result()
    XCTAssertGreaterThan(result.completePacketBytes, 0)
  }
  func testPausedCatchUpReadmitsFrozenPositionWithoutJoiningRawLive() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let snapshot = try await h.session.enterDVR(h.dvr)
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    await h.session.pause()
    let frozen = await h.session.presentationInformation()
    let task = Task { try await h.session.returnToLive(mode: .catchUp(rate: 2)) }
    try await Task.sleep(for: .milliseconds(100))
    task.cancel()
    _ = try? await task.value
    let after = await h.session.presentationInformation()
    XCTAssertEqual(after.identity?.scope.sourceID, frozen.identity?.scope.sourceID)
    XCTAssertEqual(h.server.requests.count, 1)
    inputAssertTrue(await h.session.state != .failed)
  }
  func testCatchUpRateValidation() throws {
    for rate in [Double.nan, .infinity, -.infinity, 0, 1, -1, 2.01] {
      XCTAssertThrowsError(try DVRReturnMode.catchUp(rate: rate).validatedRate())
    }
    XCTAssertEqual(try DVRReturnMode.catchUp(rate: 2).validatedRate(), 2)
    XCTAssertEqual(try DVRReturnMode.catchUp(rate: 1.5).validatedRate(), 1.5)
    XCTAssertEqual(try DVRReturnMode.immediate.validatedRate(), 1)
  }
  func testPresentationToleranceUsesBoundedCadence() {
    XCTAssertEqual(DVRReturnPolicy.tolerance(videoDuration: CMTime(value: 1, timescale: 30)), 12000)
    XCTAssertEqual(DVRReturnPolicy.tolerance(videoDuration: CMTime(value: 1, timescale: 120)), 9000)
    XCTAssertEqual(DVRReturnPolicy.tolerance(videoDuration: CMTime(value: 1, timescale: 2)), 45000)
    XCTAssertEqual(DVRReturnPolicy.tolerance(videoDuration: nil), 22500)
  }
}

@OutputActor private final class DVRPresentationShelf {
  private var samples: [CMSampleBuffer] = []
  var flushed = false
  func append(_ sample: CMSampleBuffer) {
    if samples.count < 64 { samples.append(sample) }
  }
  func clear() { samples.removeAll() }
  private var trailing: CMSampleBuffer?
  func moveClockPastNext(on backend: FakeOutput) -> Bool {
    while !samples.isEmpty {
      let sample = samples.removeFirst()
      let time = CMSampleBufferGetPresentationTimeStamp(sample)
      guard CMTimeCompare(time, backend.currentTime) > 0 else { continue }
      backend.currentTime = CMTimeAdd(time, CMSampleBufferGetDuration(sample))
      trailing = sample
      return true
    }
    return false
  }
  func showTrailing(on backend: FakeOutput) { backend.displayedSample = trailing }
  func displayNext(on backend: FakeOutput) {
    while !samples.isEmpty {
      let sample = samples.removeFirst()
      let time = CMSampleBufferGetPresentationTimeStamp(sample)
      guard CMTimeCompare(time, backend.currentTime) > 0 else { continue }
      backend.displayedSample = sample
      backend.currentTime = time
      return
    }
  }
}
