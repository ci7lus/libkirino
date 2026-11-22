// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRReceptionRecoveryTests: XCTestCase, @unchecked Sendable {
  func testCaptureFailureCanRestartWithoutSecondHTTPConnection() async throws {
    try await checkCaptureRestart(largeBudget: false)
  }
  func testRestartWorksWithinOriginalInputReservation() async throws {
    try await checkCaptureRestart(largeBudget: true)
  }
  func testRestartRetainsPreviousGenerationEndReason() async throws {
    try await checkCaptureRestart(largeBudget: false)
  }
  func testStaleReceiverCannotEndRestartedRecording() async throws {
    try await checkCaptureRestart(largeBudget: false)
  }
  func testRestartRefusesActiveOrDrainingRecording() async throws {
    let h = try await FailedCaptureHarness()
    addTeardownBlock { await h.close() }
    _ = try await h.dvr.restartReception()
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    defer { try? FileManager.default.removeItem(at: path) }
    let job = try await h.dvr.record(from: .liveEdge, to: path)
    do {
      _ = try await h.dvr.restartReception()
      XCTFail("active recording was reset")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.cause, .precondition(.recordingsDraining))
    }
    try await job.finish()
    _ = await job.result()
  }
  func testRestartRejectsTerminalRawInputWithCause() async throws {
    let h = try await FailedCaptureHarness()
    addTeardownBlock { await h.close() }
    h.server.disconnect()
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      let state = await h.input.receptionState()
      if case .receiving = state {
        await Task.yield()
        continue
      }
      break
    }
    let old = await h.dvr.status().dvrID
    do {
      _ = try await h.dvr.restartReception()
      XCTFail("terminal upstream accepted")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.cause, .precondition(.inputRecreationRequired))
      XCTAssertNotNil(failure.context.inputTermination)
      XCTAssertEqual(
        failure.context.status?.recordingAvailability, .blocked(.inputRecreationRequired))
      XCTAssertEqual(failure.context.status?.dvrID, old)
    }
    XCTAssertEqual(h.server.requests.count, 1)
  }
  func testFinishAndCancelRejectRestart() async throws {
    for finish in [false, true] {
      let h = try await FailedCaptureHarness()
      if finish { _ = try await h.dvr.finish() } else { _ = await h.dvr.cancel() }
      do {
        _ = try await h.dvr.restartReception()
        XCTFail("explicit termination was restarted")
      } catch let failure as DVRFailure {
        XCTAssertEqual(failure.context.cause, .precondition(.terminalState))
      }
      await h.close()
    }
  }
  func testRestartRequiresHistoryReaderRelease() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let held = try await historySnapshot(h.dvr)
    var reader: DVRPlaybackSource? = try await h.dvr.playbackSource(
      at: XCTUnwrap(held.ranges.first?.begin))
    XCTAssertNotNil(reader)
    await failCapture(h.dvr)
    do {
      _ = try await h.dvr.restartReception()
      XCTFail("held reader was reset")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.cause, .precondition(.historyInUse))
    }
    reader = nil
    _ = try await h.dvr.restartReception()
    inputAssertEqual(await h.dvr.status().readerCount, 0)
  }
  func testRestartKeepsOldSnapshotAndExportValid() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let held = try await historySnapshot(h.dvr)
    let range = try XCTUnwrap(held.ranges.first)
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    defer { try? FileManager.default.removeItem(at: path) }
    let export = try await h.dvr.export(range, to: path)
    await failCapture(h.dvr)
    _ = try await h.dvr.restartReception()
    XCTAssertEqual(held.ranges.first?.begin, range.begin)
    do {
      _ = try await h.dvr.playbackSource(at: range.begin)
      XCTFail("old token accepted")
    } catch let failure as DVRFailure { XCTAssertEqual(failure.kind, .rejected) }
    let saved = await export.result()
    let bytes = try Data(contentsOf: path)
    XCTAssertGreaterThan(saved.completePacketBytes, 0)
    XCTAssertEqual(saved.completePacketBytes, UInt64(bytes.count))
    XCTAssertEqual(bytes.count % 188, 0)
    for offset in stride(from: 0, to: bytes.count, by: 188) { XCTAssertEqual(bytes[offset], 0x47) }
  }
  func testRestartAllocationFailurePreservesOldHistory() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let held = try await historySnapshot(h.dvr)
    await failCapture(h.dvr)
    let before = await h.dvr.status()
    let value = await h.dvr.native
    let scope = try XCTUnwrap(value)
    do {
      let credit = try scope.reserve(
        (64 << 20) - Int(scope.statusValue().memory.reserved_bytes) - (512 << 10),
        operation: .reserve, stage: .reserve)
      do {
        _ = try await h.dvr.restartReception()
        XCTFail("reset ignored total limit")
      } catch let failure as DVRFailure {
        XCTAssertEqual(failure.context.stage, .restart)
        XCTAssertEqual(failure.kind, .limit)
        XCTAssertEqual(failure.context.status?.dvrID, before.dvrID)
      }
      withExtendedLifetime(credit) {}
    }
    XCTAssertFalse(held.ranges.isEmpty)
    _ = try await h.dvr.restartReception()
  }
  func testPastZeroReceptionRestartDoesNotAllocateHistory() async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 8 << 20))
    let raw = try await input.attach(.livePlayback)
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 128 << 20),
        resourceLimits: .init(maxTotalBytes: 4 << 20)))
    addTeardownBlock {
      _ = await dvr.cancel()
      raw.driver.cancel()
      await raw.driver.join()
      server.stop()
    }
    try await dvr.start(input)
    _ = try await dvr.restartReception()
    let state = await dvr.status()
    let snapshot = try await dvr.snapshot()
    XCTAssertEqual(state.memory.reservedBytes, 0)
    XCTAssertEqual(snapshot.availability, .disabled)
    XCTAssertTrue(state.captureActive)
  }
  func testRestartThenEnterDVRReopensAdmission() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    _ = try await historySnapshot(h.dvr)
    await failCapture(h.dvr)
    _ = try await h.dvr.restartReception()
    h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 20 * 90000))
    let snapshot = try await historySnapshot(h.dvr)
    let ticket = try await h.dvr.prepareEntry(at: XCTUnwrap(snapshot.ranges.first?.begin))
    let committed = try ticket.commit()
    XCTAssertEqual(committed.snapshot.window, .active)
  }
  func testRecordingReceiverEndUsesCurrentHistoryAfterLiveReturnClear() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    defer { try? FileManager.default.removeItem(at: path) }
    let job = try await h.dvr.record(from: .liveEdge, to: path)
    _ = try await h.session.enterDVR(h.dvr)
    let before = await h.dvr.status().dvrID
    let supply = Task {
      try? await Task.sleep(for: .milliseconds(100))
      h.server.sendLive(dvrShiftedTimestamps(h.data, ticks: 20 * 90000))
    }
    _ = try await h.session.returnToLive()
    await supply.value
    let after = await h.dvr.status().dvrID
    XCTAssertNotEqual(before, after)
    h.server.disconnect()
    let ended = ContinuousClock.now + .seconds(3)
    while await h.dvr.status().lifecycle == .receiving, ContinuousClock.now < ended {
      await Task.yield()
    }
    let state = await h.dvr.status()
    XCTAssertNotEqual(state.lifecycle, .receiving)
    XCTAssertEqual(state.lastReceiveEnd?.scopeID, after)
    if state.lifecycle == .receiving { await job.cancel() }
    _ = await job.result()
  }
  func testRestartCaptureAdmissionFailurePreservesLiveInput() async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 400000))
    let raw = try await input.attach(.livePlayback)
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 65536)))
    addTeardownBlock {
      _ = await dvr.cancel()
      raw.driver.cancel()
      await raw.driver.join()
      server.stop()
    }
    try await dvr.start(input)
    do {
      _ = try await dvr.restartReception()
      XCTFail("capture admission exceeded input budget")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.stage, .captureAttach)
      XCTAssertEqual(failure.context.resource?.kind, .inputTotal)
      XCTAssertEqual(failure.context.status?.dvrID, nil)
    }
    inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
    XCTAssertEqual(server.requests.count, 1)
  }
  func testRestartCancellationDuringCaptureAttachNeverCommits() async throws {
    try await checkRestartInvalidation(cancelSession: false)
  }
  func testCancelDuringRestartPreventsLateReceiverLaunch() async throws {
    try await checkRestartInvalidation(cancelSession: true)
  }
  private func checkRestartInvalidation(cancelSession: Bool) async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live, headers: { await gate.headers() }),
      configuration: .init(maxTotalBytes: 8 << 20))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 4 << 20)))
    addTeardownBlock {
      await gate.release()
      _ = await dvr.cancel()
      server.stop()
    }
    try await dvr.start(input)
    let restarting = Task { try await dvr.restartReception() }
    let deadline = ContinuousClock.now + .seconds(3)
    while await gate.calls == 0, ContinuousClock.now < deadline { await Task.yield() }
    let stopping: Task<DVRCancellationResult, Never>?
    if cancelSession {
      stopping = Task { await dvr.cancel() }
      let stoppingDeadline = ContinuousClock.now + .seconds(3)
      while await dvr.status().lifecycle != .cancelling, ContinuousClock.now < stoppingDeadline {
        await Task.yield()
      }
    } else {
      stopping = nil
      restarting.cancel()
    }
    await gate.release()
    do {
      _ = try await restarting.value
      XCTFail("cancelled restart committed")
    } catch let failure as DVRFailure { XCTAssertEqual(failure.kind, .cancelled) }
    _ = await stopping?.value
    let state = await dvr.status()
    XCTAssertFalse(state.captureActive)
    XCTAssertNil(state.dvrID)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
  }
  func testRecordingCompletionCannotRetireNewRecording() async throws {
    try await checkRecordingRetirement(restart: false)
  }
  func testSequentialRecordingsSkipUncapturedBytesOnSameConnection() async throws {
    try await checkSequentialRecordings(sealedHistory: false)
  }
  func testSealedHistoryRecordingsSkipUncapturedBytesOnSameConnection() async throws {
    try await checkSequentialRecordings(sealedHistory: true)
  }
  private func checkSequentialRecordings(sealedHistory: Bool) async throws {
    let body = dvrTransport()
    let server = try HTTPFixtureServer(.persistent, body: body)
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 12 << 20))
    let raw = try await input.attach(.livePlayback)
    var limits = DVRResourceLimits(maxTotalBytes: 8 << 20)
    limits.indexBytes = 1 << 20
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: sealedHistory ? 32768 : 0, futureBufferBytes: 0),
        resourceLimits: limits))
    addTeardownBlock {
      _ = await dvr.cancel()
      raw.driver.cancel()
      await raw.driver.join()
      server.stop()
    }
    try await dvr.start(input)
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    func waitForRawBytes(_ count: Int) async throws {
      let deadline = ContinuousClock.now + .seconds(3)
      while await input.statistics().subscriberQueueBytes < count, ContinuousClock.now < deadline {
        await Task.yield()
      }
      let queued = await input.statistics().subscriberQueueBytes
      XCTAssertGreaterThanOrEqual(queued, count)
    }
    func sendPackets(_ marker: UInt8) async throws -> Data {
      var bytes = Data()
      for number in 0..<5 {
        var packet = Data(repeating: marker, count: 188)
        packet[0] = 0x47
        packet[1] = 0x1f
        packet[2] = 0xff
        packet[3] = 0x10 | UInt8(number)
        bytes.append(packet)
        server.sendLive(packet)
        try await Task.sleep(for: .milliseconds(30))
      }
      return bytes
    }
    try await waitForRawBytes(body.count)
    var held: DVRSnapshot?
    if sealedHistory {
      server.sendLive(body)
      held = try await historySnapshot(dvr)
      let ticket = try await dvr.prepareEntry(at: XCTUnwrap(held?.ranges.first?.begin))
      await dvr.completeEntry(try ticket.commit().receipt)
    }
    let first = try await dvr.record(from: .liveEdge, to: folder.appendingPathComponent("first.ts"))
    let firstBytes = try await sendPackets(30)
    try await first.finish()
    let retained = await first.result()
    XCTAssertEqual(try Data(contentsOf: retained.destination), firstBytes)
    let before = await dvr.status()
    XCTAssertFalse(before.captureActive)
    _ = try await sendPackets(60)
    try await waitForRawBytes(body.count * (sealedHistory ? 2 : 1) + 1880)
    let second = try await dvr.record(
      from: .liveEdge, to: folder.appendingPathComponent("second.ts"))
    let expected = try await sendPackets(90)
    try await second.finish()
    let saved = await second.result()
    XCTAssertEqual(saved.end, .finished)
    XCTAssertEqual(try Data(contentsOf: saved.destination), expected)
    let after = await dvr.status()
    XCTAssertEqual(after.lifecycle, .receiving)
    XCTAssertEqual(after.dvrID, before.dvrID)
    XCTAssertEqual(after.connectionRevision, before.connectionRevision)
    XCTAssertEqual(server.requests.count, 1)
    withExtendedLifetime(held) {}
  }
  func testRecordingCompletionCannotRetireRestartedReceiver() async throws {
    try await checkRecordingRetirement(restart: true)
  }
  private func checkRecordingRetirement(restart: Bool) async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 6 << 20))
    let raw = try await input.attach(.livePlayback)
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 4 << 20)))
    let gate = DVRRetirementTestGate()
    addTeardownBlock {
      await dvr.observeCaptureRetirement(nil)
      await gate.release()
      _ = await dvr.cancel()
      raw.driver.cancel()
      await raw.driver.join()
      server.stop()
    }
    try await dvr.start(input)
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let first = try await dvr.record(from: .liveEdge, to: folder.appendingPathComponent("first.ts"))
    await dvr.observeCaptureRetirement { await gate.park() }
    try await first.finish()
    let parked = await gate.waitUntilParked()
    XCTAssertTrue(parked)
    let before = await dvr.status()
    if restart {
      guard case .restarted = try await dvr.restartReception() else {
        await gate.release()
        return XCTFail("retiring capture was treated as healthy")
      }
    }
    let second = try await dvr.record(
      from: .liveEdge, to: folder.appendingPathComponent("second.ts"))
    await gate.release()
    let retained = await first.result()
    let active = await dvr.status()
    XCTAssertTrue(active.captureActive)
    XCTAssertNotNil(active.dvrID)
    if !restart { XCTAssertEqual(active.dvrID, before.dvrID) }
    var expected = Data()
    for number in 0..<5 {
      var packet = Data(repeating: UInt8(number + 30), count: 188)
      packet[0] = 0x47
      packet[1] = 0x1f
      packet[2] = 0xff
      packet[3] = 0x10 | UInt8(number)
      expected.append(packet)
      server.sendLive(packet)
      try await Task.sleep(for: .milliseconds(30))
    }
    try await second.finish()
    let saved = await second.result()
    XCTAssertEqual(saved.completePacketBytes, UInt64(expected.count))
    XCTAssertEqual(try Data(contentsOf: saved.destination), expected)
    XCTAssertEqual(retained.end, .finished)
    let peak = await input.statistics().peakBytes
    XCTAssertLessThanOrEqual(peak, 6 << 20)
  }
  private func historySnapshot(_ dvr: DVRSession) async throws -> DVRSnapshot {
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      let snapshot = try await dvr.snapshot()
      if !snapshot.ranges.isEmpty { return snapshot }
      await Task.yield()
    }
    throw DVRFailure.precondition(.unavailable, operation: .snapshot, stage: .snapshot)
  }
  private func failCapture(_ dvr: DVRSession) async {
    let state = await dvr.status()
    await dvr.receiveEnded(
      .init(
        scopeID: state.dvrID!, receiverGeneration: 1,
        receptionID: state.receptionID!, connectionRevision: state.connectionRevision!,
        cause: .inputFailure(
          .noMemory, .init(kind: .captureQueue, unit: .bytes, requested: 4096, used: 0, limit: 512))
      ))
  }
  private func checkCaptureRestart(largeBudget: Bool) async throws {
    let h = try await FailedCaptureHarness(largeBudget: largeBudget)
    addTeardownBlock { await h.close() }
    let before = await h.dvr.status()
    let stats = await h.input.statistics()
    XCTAssertEqual(before.lifecycle, .failed)
    XCTAssertNotNil(before.lastReceiveEnd)
    let result = try await h.dvr.restartReception()
    guard case .restarted(let previous, let after) = result else {
      return XCTFail("failed capture must restart")
    }
    XCTAssertEqual(previous, before.dvrID)
    XCTAssertNotEqual(after.dvrID, before.dvrID)
    XCTAssertEqual(after.lastReceiveEnd, before.lastReceiveEnd)
    XCTAssertEqual(after.recordingAvailability, .canAttempt)
    inputAssertEqual(await h.input.statistics().connectionRevision, stats.connectionRevision)
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 1)
    XCTAssertEqual(h.server.requests.count, 1)
    if largeBudget {
      inputAssertEqual(await h.input.statistics().reservedBytes, h.inputConfiguration.maxTotalBytes)
    }
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    defer { try? FileManager.default.removeItem(at: path) }
    let job = try await h.dvr.record(from: .liveEdge, to: path)
    let stale = try XCTUnwrap(before.lastReceiveEnd)
    await h.dvr.receiveEnded(stale)
    inputAssertEqual(await h.dvr.status().lifecycle, .receiving)
    var expected = Data()
    for number in 0..<5 {
      var packet = Data(repeating: UInt8(number), count: 188)
      packet[0] = 0x47
      packet[1] = 0x1f
      packet[2] = 0xff
      packet[3] = 0x10 | UInt8(number)
      expected.append(packet)
      h.server.sendLive(packet)
      try await Task.sleep(for: .milliseconds(30))
    }
    try await job.finish()
    let saved = await job.result()
    XCTAssertEqual(saved.completePacketBytes, UInt64(expected.count))
    XCTAssertEqual(saved.completePacketBytes % 188, 0)
    XCTAssertEqual(try Data(contentsOf: path), expected)
    let deadline = ContinuousClock.now + .seconds(2)
    while await h.dvr.status().jobCount > 0, ContinuousClock.now < deadline { await Task.yield() }
    guard case .alreadyReceiving = try await h.dvr.restartReception() else {
      return XCTFail("healthy capture changed history")
    }
  }
  func testChangedReceptionRecordingReportsRecoveryRequired() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    _ = try await h.session.enterDVR(h.dvr)
    let before = await h.dvr.status()
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    do {
      _ = try await h.dvr.record(from: .liveEdge, to: path)
      XCTFail("changed binding accepted")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.stage, .recordBind)
      XCTAssertEqual(failure.context.cause, .precondition(.recoveryRequired))
      XCTAssertEqual(failure.context.status?.dvrID, before.dvrID)
    }
    inputAssertEqual(
      await h.dvr.status().recordingAvailability, .requiresRecovery(.recoveryRequired))
    XCTAssertFalse(FileManager.default.fileExists(atPath: path.path))
  }
}

private final class FailedCaptureHarness: @unchecked Sendable {
  let server: HTTPFixtureServer
  let inputConfiguration: LiveInputConfiguration
  let input: LiveInputSession
  let dvr: DVRSession
  let raw: LiveInputLease
  init(largeBudget: Bool = false) async throws {
    server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let gate = DVRHeaderGate()
    var limits = DVRResourceLimits(maxTotalBytes: (largeBudget ? 224 : 6) << 20)
    limits.indexBytes = 1 << 20
    let configuration = DVRConfiguration(
      buffers: .init(
        pastBufferBytes: largeBudget ? 64 << 20 : 188 * 64,
        futureBufferBytes: largeBudget ? 128 << 20 : 188 * 64), resourceLimits: limits)
    inputConfiguration =
      largeBudget
      ? try LiveInputConfiguration(forDVR: configuration, dvrIngressBytes: 512)
      : LiveInputConfiguration(maxTotalBytes: 8 << 20, dvrIngressBytes: 512)
    input = try LiveInputSession(
      request: .init(url: server.url, kind: .live, headers: { await gate.headers() }),
      configuration: inputConfiguration)
    dvr = try DVRSession(configuration: configuration)
    let input = input
    let dvr = dvr
    let live = Task { try await input.attach(.livePlayback) }
    let capture = Task { try await dvr.start(input) }
    let deadline = ContinuousClock.now + .seconds(3)
    let target =
      limits.maxTotalBytes + inputConfiguration.inputBufferBytes
      + inputConfiguration.liveReaderBytes + inputConfiguration.dvrIngressBytes
    while await input.statistics().reservedBytes < target, ContinuousClock.now < deadline {
      await Task.yield()
    }
    await gate.release()
    raw = try await live.value
    try await capture.value
    let failed = ContinuousClock.now + .seconds(3)
    while await dvr.status().lifecycle != .failed, ContinuousClock.now < failed {
      await Task.yield()
    }
  }
  func close() async {
    _ = await dvr.cancel()
    raw.driver.cancel()
    await raw.driver.join()
    server.stop()
  }
}

private actor DVRRetirementTestGate {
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
