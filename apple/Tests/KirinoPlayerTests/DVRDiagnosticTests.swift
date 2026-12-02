// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRDiagnosticTests: XCTestCase, @unchecked Sendable {
  func testStartHTTPFailureReportsCaptureAttachStage() async throws {
    let server = try HTTPFixtureServer(.unauthorized, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 8 << 20))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0), resourceLimits: limits))
    addTeardownBlock {
      _ = await dvr.cancel()
      server.stop()
    }
    do {
      try await dvr.start(input)
      XCTFail("unauthorized capture started")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.operation, .start)
      XCTAssertEqual(failure.context.stage, .captureAttach)
      XCTAssertEqual(failure.context.cause, .input(.ioError))
      XCTAssertNotNil(failure.context.status?.dvrID)
      XCTAssertEqual(failure.context.status?.lifecycle, .failed)
    }
  }
  func testNativeLimitAndNoMemoryHaveDifferentKinds() throws {
    for (status, kind) in [(KIRINO_LIMIT, DVRFailureKind.limit), (KIRINO_NO_MEMORY, .noMemory)] {
      do {
        try checkDVRResult(status, operation: .snapshot, stage: .snapshot)
        XCTFail("native admission failure accepted")
      } catch let failure as DVRFailure {
        XCTAssertEqual(failure.kind, kind)
        XCTAssertEqual(failure.context.stage, .snapshot)
        XCTAssertEqual(failure.context.cause, .native(status: Int32(status.rawValue), reason: nil))
      }
    }
  }
  func testRejectedHistoryAllocationFailurePreservesNoMemory() throws {
    let native = historyAllocationFailureStatus()
    let status = DVRStatus(
      native: native, lifecycle: .receiving, captureActive: false, lastReceiveEnd: nil)
    let history = try XCTUnwrap(status.lastHistoryEnd)
    let reason = DVRReason(KIRINO_DVR_HISTORY_FAILED)
    let failures = [
      DVRFailure.rejected(reason, operation: .reader, stage: .readerRead, status: status),
      DVRFailure.rejected(reason, operation: .reader, stage: .readerRead, history: history),
    ]
    for failure in failures {
      XCTAssertEqual(failure.kind, .noMemory)
      XCTAssertEqual(
        failure.context.cause, .native(status: Int32(KIRINO_NO_MEMORY.rawValue), reason: reason))
      XCTAssertEqual(failure.context.resource?.kind, .systemAllocation)
      XCTAssertEqual(failure.context.resource?.requested, 4096)
      XCTAssertEqual(failure.context.resource?.used, 1024)
      XCTAssertEqual(failure.context.resource?.limit, 8192)
    }
    XCTAssertEqual(failures[0].context.status, status)
    XCTAssertNil(failures[1].context.status)
  }
  func testCapacityHistoryIsNormalAndRejectedCatchUpKeepsResourceDetails() throws {
    for (kind, unit) in [
      (KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT),
      (KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_BYTES),
      (KIRINO_DVR_RESOURCE_TOTAL, KIRINO_DVR_UNIT_BYTES),
      (KIRINO_DVR_RESOURCE_HISTORY, KIRINO_DVR_UNIT_BYTES),
    ] {
      var native = historyAllocationFailureStatus()
      native.reason = KIRINO_DVR_LIMIT
      native.last_history_end.kind = KIRINO_DVR_HISTORY_CAPACITY_LIMIT
      native.last_history_end.detail.native_status = KIRINO_LIMIT
      native.last_history_end.detail.reason = KIRINO_DVR_LIMIT
      native.last_history_end.detail.resource.kind = kind
      native.last_history_end.detail.resource.unit = unit
      let status = DVRStatus(
        native: native, lifecycle: .receiving, captureActive: false, lastReceiveEnd: nil)
      guard case .capacityLimit(let resource) = status.lastHistoryEnd?.cause else {
        return XCTFail("Capacity must be distinct from a history failure")
      }
      XCTAssertEqual(resource, DVRResourceFailure(native.last_history_end.detail.resource))
      let failure = DVRFailure.rejected(
        DVRReason(KIRINO_DVR_LIMIT), operation: .returnToLive,
        stage: .returnToLive, status: status)
      XCTAssertEqual(failure.kind, .limit)
      XCTAssertEqual(
        failure.context.cause,
        .native(status: Int32(KIRINO_LIMIT.rawValue), reason: DVRReason(KIRINO_DVR_LIMIT)))
      XCTAssertEqual(failure.context.resource, resource)
      XCTAssertEqual(failure.context.status, status)
      let unrelated = DVRFailure.rejected(
        .futureLimit, operation: .returnToLive, stage: .returnToLive, status: status)
      XCTAssertNil(unrelated.context.resource)
      XCTAssertEqual(unrelated.context.cause, .native(status: 0, reason: .futureLimit))
    }
  }
  func testRejectedDoesNotReuseUnrelatedHistoryFailure() {
    for mismatch in 0..<4 {
      var native = historyAllocationFailureStatus()
      switch mismatch {
      case 0: native.last_history_end.dvr_id += 1
      case 1: native.last_history_end.reception_id += 1
      case 2: native.last_history_end.connection_revision += 1
      default: native.last_history_end.detail.reason = KIRINO_DVR_LIMIT
      }
      let status = DVRStatus(
        native: native, lifecycle: .receiving, captureActive: false, lastReceiveEnd: nil)
      let reason = DVRReason(KIRINO_DVR_HISTORY_FAILED)
      let failure = DVRFailure.rejected(
        reason, operation: .returnToLive, stage: .returnToLive, status: status)
      XCTAssertEqual(failure.kind, .rejected, "mismatch \(mismatch)")
      XCTAssertEqual(
        failure.context.cause, .native(status: Int32(KIRINO_OK.rawValue), reason: reason),
        "mismatch \(mismatch)")
      XCTAssertNil(failure.context.resource, "mismatch \(mismatch)")
      XCTAssertEqual(failure.context.status, status, "mismatch \(mismatch)")
    }
  }
  func testRejectedFutureLimitRemainsNormalWindowEnd() {
    var native = historyAllocationFailureStatus()
    native.last_history_end.kind = KIRINO_DVR_HISTORY_FUTURE_LIMIT
    native.reason = KIRINO_DVR_FUTURE_LIMIT
    let status = DVRStatus(
      native: native, lifecycle: .receiving, captureActive: false, lastReceiveEnd: nil)
    let failure = DVRFailure.rejected(
      .futureLimit, operation: .returnToLive, stage: .returnToLive, status: status)
    XCTAssertEqual(failure.kind, .rejected)
    XCTAssertEqual(
      failure.context.cause, .native(status: Int32(KIRINO_OK.rawValue), reason: .futureLimit))
    XCTAssertNil(failure.context.resource)
    XCTAssertEqual(failure.context.status, status)
  }
  private func historyAllocationFailureStatus() -> KirinoDVRStatus {
    var native = KirinoDVRStatus()
    native.dvr_id = 11
    native.reception_id = 22
    native.connection_revision = 33
    native.reason = KIRINO_DVR_HISTORY_FAILED
    native.last_history_end.kind = KIRINO_DVR_HISTORY_FAILURE
    native.last_history_end.dvr_id = native.dvr_id
    native.last_history_end.reception_id = native.reception_id
    native.last_history_end.connection_revision = native.connection_revision
    native.last_history_end.detail.stage = KIRINO_DVR_STAGE_HISTORY_PACKET
    native.last_history_end.detail.native_status = KIRINO_NO_MEMORY
    native.last_history_end.detail.has_reason = true
    native.last_history_end.detail.reason = KIRINO_DVR_HISTORY_FAILED
    native.last_history_end.detail.has_resource = true
    native.last_history_end.detail.resource.kind = KIRINO_DVR_RESOURCE_SYSTEM_ALLOCATION
    native.last_history_end.detail.resource.unit = KIRINO_DVR_UNIT_BYTES
    native.last_history_end.detail.resource.requested = 4096
    native.last_history_end.detail.resource.used = 1024
    native.last_history_end.detail.resource.limit = 8192
    return native
  }
  func testDVRReservationReportsSharedInputBudget() async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    defer { server.stop() }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 2 << 20))
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 4 << 20)))
    do {
      try await dvr.start(input)
      XCTFail("input budget ignored")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.kind, .limit)
      XCTAssertEqual(failure.context.stage, .nativeCreate)
      XCTAssertEqual(failure.context.resource?.kind, .inputTotal)
      XCTAssertEqual(failure.context.resource?.requested, 4 << 20)
      XCTAssertEqual(failure.context.resource?.used, 0)
      XCTAssertEqual(failure.context.resource?.limit, 2 << 20)
      XCTAssertEqual(failure.context.status?.lifecycle, .failed)
    }
    _ = await dvr.cancel()
  }
  func testStatusIsAvailableWhenSnapshotQuotaIsExhausted() async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 8 << 20))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.snapshotBytes = 1
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: 188 * 64,
          futureBufferBytes: 188 * 64), resourceLimits: limits))
    addTeardownBlock {
      _ = await dvr.cancel()
      server.stop()
    }
    try await dvr.start(input)
    do {
      _ = try await dvr.snapshot()
      XCTFail("snapshot quota ignored")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.kind, .limit)
      XCTAssertEqual(failure.context.resource?.kind, .snapshot)
      XCTAssertEqual(failure.context.resource?.limit, 1)
      XCTAssertEqual(failure.context.status?.lifecycle, .receiving)
    }
    let before = await dvr.status()
    let after = await dvr.status()
    XCTAssertEqual(before.lifecycle, .receiving)
    XCTAssertEqual(after.lifecycle, .receiving)
    // Capture can change total reservations between actor calls. Status must
    // remain available without consuming the exhausted snapshot quota.
    XCTAssertEqual(before.snapshotBytes, 0)
    XCTAssertEqual(after.snapshotBytes, 0)
    XCTAssertNotNil(before.dvrID)
    XCTAssertEqual(before.dvrID, after.dvrID)
  }
  func testRecordLifecycleRefusalDiffersFromNativeBindFailure() async throws {
    let dvr = try DVRSession(
      configuration: .init(buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0)))
    do {
      _ = try await dvr.record(
        from: .liveEdge,
        to: FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString))
      XCTFail("idle recording admitted")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.kind, .invalidOperation)
      XCTAssertEqual(failure.context.stage, .recordPrecondition)
      XCTAssertEqual(failure.context.cause, .precondition(.notReceiving))
      XCTAssertEqual(failure.context.status?.lifecycle, .idle)
    }
    var native: OpaquePointer?
    var limits = try DVRConfiguration(buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0))
      .native
    XCTAssertEqual(kirino_dvr_create(nil, &limits, &native, nil), KIRINO_OK)
    defer { kirino_dvr_release(native) }
    XCTAssertEqual(kirino_dvr_bind_source(native, .init(value: 101), 1, 1, nil), KIRINO_OK)
    var detail = KirinoDVRFailureDetail()
    let status = kirino_dvr_bind_source(native, .init(value: 102), 2, 2, &detail)
    do {
      try checkDVRResult(status, operation: .record, stage: .recordBind, detail: detail)
      XCTFail("reception mismatch admitted")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.kind, .invalidOperation)
      XCTAssertEqual(failure.context.stage, .recordBind)
      XCTAssertEqual(
        failure.context.cause, .native(status: Int32(KIRINO_INVALID_DATA.rawValue), reason: nil))
    }
  }
  func testCaptureQueueFailureDoesNotStopLiveSubscriber() async throws {
    let server = try HTTPFixtureServer(.persistent, body: dvrTransport())
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live, headers: { await gate.headers() }),
      configuration: .init(maxTotalBytes: 8 << 20, dvrIngressBytes: 1))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 64),
        resourceLimits: limits))
    let capture = Task { try await dvr.start(input) }
    let playing = Task { try await input.attach(.livePlayback) }
    addTeardownBlock {
      await gate.release()
      _ = await dvr.cancel()
      if let playback = try? await playing.value { await input.detach(playback) }
      _ = try? await capture.value
      server.stop()
    }
    let openingDeadline = ContinuousClock.now + .seconds(2)
    while await input.statistics().reservedBytes < (4 << 20) + 262144 + 65536 + 1,
      ContinuousClock.now < openingDeadline
    { await Task.yield() }
    await gate.release()
    try await capture.value
    let playback = try await playing.value
    guard case .bytes = await InputTestDriver.read(playback.driver) else {
      return XCTFail("live subscriber failed")
    }
    let deadline = ContinuousClock.now + .seconds(2)
    while await dvr.status().lifecycle != .failed, ContinuousClock.now < deadline {
      await Task.yield()
    }
    let state = await dvr.status()
    XCTAssertEqual(state.lifecycle, .failed)
    guard case .inputFailure(.noMemory, let resource) = state.lastReceiveEnd?.cause else {
      return XCTFail("capture cause lost")
    }
    XCTAssertEqual(resource?.kind, .captureQueue)
    XCTAssertEqual(resource?.limit, 1)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
  }
  func testOldReceiverEndCannotFailCurrentReception() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 8 << 20))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 64),
        resourceLimits: limits))
    addTeardownBlock {
      _ = await dvr.cancel()
      server.stop()
    }
    try await dvr.start(input)
    let before = await dvr.status()
    await dvr.receiveEnded(
      .init(
        scopeID: try XCTUnwrap(before.dvrID), receiverGeneration: 0,
        receptionID: try XCTUnwrap(before.receptionID),
        connectionRevision: try XCTUnwrap(before.connectionRevision),
        cause: .inputFailure(.ioError, nil)))
    let after = await dvr.status()
    XCTAssertEqual(after.lifecycle, .receiving)
    XCTAssertTrue(after.captureActive)
    XCTAssertNil(after.lastReceiveEnd)
  }
  func testNormalWindowSealDoesNotBecomeInputFailure() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, body: dvrTransport())
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: .init(maxTotalBytes: 8 << 20))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.jobs = 0
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0),
        resourceLimits: limits))
    addTeardownBlock {
      _ = await dvr.cancel()
      server.stop()
    }
    try await dvr.start(input)
    let deadline = ContinuousClock.now + .seconds(2)
    var snapshot = try await dvr.snapshot()
    while snapshot.ranges.isEmpty, ContinuousClock.now < deadline {
      await Task.yield()
      snapshot = try await dvr.snapshot()
    }
    var position = try XCTUnwrap(snapshot.ranges.first?.begin).native
    let native = await dvr.native
    let scope = try XCTUnwrap(native)
    var window = KirinoDVRWindowResult()
    XCTAssertEqual(dvrEnterWindow(scope.handle, &position, &window), KIRINO_OK)
    server.releaseDelayedBodies()
    while await dvr.status().captureActive, ContinuousClock.now < deadline { await Task.yield() }
    let state = await dvr.status()
    XCTAssertEqual(state.lifecycle, .receiving)
    XCTAssertFalse(state.captureActive)
    XCTAssertEqual(state.lastHistoryEnd?.cause, .futureLimit)
    guard case .windowSealed = state.lastReceiveEnd?.cause else {
      return XCTFail("window stop lost")
    }
  }
}
