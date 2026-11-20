// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTApplicationPresentationTests: XCTestCase, @unchecked Sendable {
  func testPendingReportsMissingAITOrTheNativeEvidenceFailure() {
    func pending(_ reason: KirinoProjectionReason) -> MMTApplicationPresentationState {
      var state = KirinoMMTApplicationStateView()
      var projection = KirinoMMTApplicationProjectionView()
      state.has_route = true
      projection.state = KIRINO_PROJECTION_KNOWN
      projection.reason = reason
      return .init(
        native: state, observation: .init(), presentationEpoch: 1, recording: false,
        projection: projection)
    }
    XCTAssertEqual(pending(KIRINO_PROJECTION_NO_REASON).status, .pending)
    XCTAssertEqual(pending(KIRINO_PROJECTION_NO_REASON).reason, .noEvidence)
    XCTAssertEqual(pending(KIRINO_PROJECTION_NO_UTC).reason, .noUTC)
    XCTAssertEqual(pending(KIRINO_PROJECTION_OUTSIDE_COVERAGE).reason, .outsideCoverage)
    XCTAssertEqual(pending(KIRINO_PROJECTION_LIMIT).reason, .limit)
  }
  private func state(_ version: UInt8, epoch: UInt64 = 1, routeGeneration: UInt64 = 1)
    -> MMTApplicationPresentationState
  {
    var view = KirinoMMTApplicationStateView()
    let observation = KirinoObservationID(source: .init(value: 1), acquisition_epoch: 1)
    view.service = .init(source: .init(value: 1), value: 1)
    view.has_route = true
    view.route.flow_generation = routeGeneration
    view.route.event_route_count = 3
    view.route.event_routes.0 = .init(tag: 40, packet: 0xff10)
    view.route.event_routes.1 = .init(tag: 41, packet: 0xff11)
    view.route.event_routes.2 = .init(tag: 43, packet: 0xff13)
    view.has_ait = true
    view.receipt = .init(
      collector_id: 1, request_revision: 1, observation: observation,
      service: view.service, ait_incarnation: UInt64(version), wire_version: version,
      completion_offset: 1)
    return MMTApplicationPresentationState(
      native: view, observation: observation,
      presentationEpoch: epoch, recording: false)
  }

  private func event(_ sequence: UInt64, tag: UInt8 = 40, target: Int64?, mode: UInt8 = 0)
    -> MMTApplicationPresentationEventCandidate
  {
    var wire = KirinoMMTApplicationEventView()
    wire.receipt.incarnation = sequence
    wire.receipt.tag = tag
    wire.receipt.route_generation = 1
    wire.receipt.source_packet = tag == 40 ? 0xff10 : 0xff13
    wire.receipt.observation = .init(source: .init(value: 1), acquisition_epoch: 1)
    wire.receipt.service = .init(source: .init(value: 1), value: 1)
    wire.time_mode = mode
    wire.message_id = UInt8(sequence & 255)
    return .init(
      payload: MMTApplicationEventPayload(wire),
      activationMicroseconds: 3, targetMicroseconds: target, unsupported: nil)
  }

  private func noDelivery(
    _ mailbox: MMTApplicationPresentationMailbox,
    file: StaticString = #filePath, line: UInt = #line
  ) async throws {
    let value = try await withThrowingTaskGroup(of: MMTApplicationPresentationDelivery?.self) {
      group in
      group.addTask { try await mailbox.next() }
      group.addTask {
        try await Task.sleep(for: .milliseconds(30))
        return nil
      }
      let value = try await group.next() ?? nil
      group.cancelAll()
      return value
    }
    XCTAssertNil(value, file: file, line: line)
  }

  func testFutureStateWaitsForPresentation() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    await coordinator.accept(.init(epoch: 1, receiverSequence: 10, utcLowerMicroseconds: 1))
    try await noDelivery(lease.mailbox)
    let a = state(1)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 10, utcLowerMicroseconds: 2,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 2, kind: .ait, state: a)]))
    guard case .changes(let values) = try await lease.mailbox.next() else {
      return XCTFail("Expected state")
    }
    XCTAssertEqual(values.first?.state.ait?.receipt.wireVersion, 1)
    let receipt = try XCTUnwrap(values.first?.state.ait?.receipt)
    inputAssertTrue(await coordinator.isCurrent(receipt))
    await coordinator.accept(.init(epoch: 1, receiverSequence: 20, utcLowerMicroseconds: 2))
    // Reception advancing does not replace the presented AIT.
    inputAssertTrue(await coordinator.isCurrent(receipt))
    try await noDelivery(lease.mailbox)
    let b = state(2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 20, utcLowerMicroseconds: 4,
        latestState: b,
        states: [.init(sequence: 2, activationMicroseconds: 4, kind: .ait, state: b)]))
    _ = try await lease.mailbox.next()
    inputAssertFalse(await coordinator.isCurrent(receipt))
    await coordinator.close()
  }

  func testImmediateAndNPTFireOnceAfterState() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let a = state(1)
    let immediate = event(2, target: 3)
    let npt = event(3, target: 5, mode: 2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)],
        events: [immediate, npt]))
    guard case .changes = try await lease.mailbox.next() else {
      return XCTFail("State must precede event")
    }
    guard case .event(let first) = try await lease.mailbox.next() else {
      return XCTFail("Expected immediate event")
    }
    XCTAssertEqual(first.signal.incarnation, 2)
    try await noDelivery(lease.mailbox)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 5,
        paused: true, events: [npt]))
    try await noDelivery(lease.mailbox)
    await coordinator.accept(
      .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 5, events: [npt]))
    guard case .event(let second) = try await lease.mailbox.next() else {
      return XCTFail("Expected NPT event")
    }
    XCTAssertEqual(second.signal.incarnation, 3)
    await coordinator.accept(
      .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 6, events: [immediate, npt]))
    try await noDelivery(lease.mailbox)
    await coordinator.close()
  }

  func testSeparateReferenceTagAndSelectionChange() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    do {
      try await coordinator.setEventSelection(.init(generalTags: [1, 2, 3, 4]))
      XCTFail("Only three general tags may be selected")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .invalidSelection) }
    try await coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let a = state(1)
    let old = event(2, target: 5, mode: 2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)], events: [old]
      ))
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [43], nptReferenceTag: 41))
    await coordinator.accept(
      .init(epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 5, events: [old]))
    try await noDelivery(lease.mailbox)
    let unknown = event(3, tag: 43, target: nil, mode: 2)
    await coordinator.accept(
      .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 5, events: [unknown]))
    try await noDelivery(lease.mailbox)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 6,
        events: [event(3, tag: 43, target: 6, mode: 2)]))
    guard case .event(let value) = try await lease.mailbox.next() else {
      return XCTFail("Expected updated reference")
    }
    XCTAssertEqual(value.signal.tag, 43)
    await coordinator.close()
  }

  func testOverflowRequiresNewBaseline() async throws {
    let coordinator = MMTApplicationPresentationCoordinator(
      limits: .init(maxPendingEvents: 2, maxDeliveries: 2))
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40]))
    let a = state(1)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 4, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)],
        events: [event(2, target: 50), event(3, target: 50), event(4, target: 50)]))
    guard case .gap(.pendingLimit) = try await lease.mailbox.next() else {
      return XCTFail("Expected gap")
    }
    guard case .baseline(let baseline) = try await lease.mailbox.next() else {
      return XCTFail("Expected baseline")
    }
    XCTAssertEqual(baseline.ait?.receipt.wireVersion, 1)
    await coordinator.close()
  }
  func testFastClockCrossesStatesAndLateSubscriberHasNoReplay() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let first = try await coordinator.subscribe()
    _ = try await first.mailbox.next()
    let a = state(1)
    let b = state(2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 4, utcLowerMicroseconds: 8,
        latestState: b,
        states: [
          .init(sequence: 1, activationMicroseconds: 2, kind: .ait, state: a),
          .init(sequence: 3, activationMicroseconds: 6, kind: .ait, state: b),
        ],
        events: [event(2, target: 3), event(4, target: 7)]))
    for expected: UInt8 in [1, 2] {
      guard case .changes(let values) = try await first.mailbox.next() else {
        return XCTFail("Expected state")
      }
      XCTAssertEqual(values.first?.state.ait?.receipt.wireVersion, expected)
    }
    try await noDelivery(first.mailbox)  // No general tags were selected.
    let late = try await coordinator.subscribe()
    guard case .baseline(let baseline) = try await late.mailbox.next() else {
      return XCTFail("Expected current baseline")
    }
    XCTAssertEqual(baseline.ait?.receipt.wireVersion, 2)
    try await noDelivery(late.mailbox)
    await coordinator.close()
  }

  func testMailboxOverflowAndCancellationAreBounded() async throws {
    let mailbox = MMTApplicationPresentationMailbox(capacity: 2)
    let baseline = state(1)
    for _ in 0..<10 { mailbox.enqueue(.baseline(baseline), baseline: baseline) }
    guard case .gap(.queueOverflow) = try await mailbox.next() else {
      return XCTFail("Expected overflow")
    }
    guard case .baseline = try await mailbox.next() else { return XCTFail("Expected baseline") }
    try await noDelivery(mailbox)
    mailbox.close()
    let end = try await mailbox.next()
    XCTAssertNil(end)
  }

  func testUnpresentedHistoryLossCannotHideBehindReceptionCursor() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    let a = state(1)
    let b = state(2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 100, utcLowerMicroseconds: 2,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 2, kind: .ait, state: a)]))
    _ = try await lease.mailbox.next()
    var frame = MMTApplicationPresentationFrame(
      epoch: 1, receiverSequence: 200,
      utcLowerMicroseconds: 8, latestState: b,
      states: [.init(sequence: 10, activationMicroseconds: 8, kind: .ait, state: b)])
    frame.evictedThrough = 5
    await coordinator.accept(frame)
    guard case .gap(.historyLost) = try await lease.mailbox.next() else {
      return XCTFail("Unpresented history was lost")
    }
    guard case .baseline(let value) = try await lease.mailbox.next() else {
      return XCTFail("Expected resynchronization")
    }
    XCTAssertEqual(value.ait?.receipt.wireVersion, 2)
    await coordinator.close()
  }

  func testMailboxByteLimitReportsGapAndLimitedBaseline() async throws {
    let mailbox = MMTApplicationPresentationMailbox(capacity: 64, byteCapacity: 1)
    let baseline = state(1)
    mailbox.enqueue(.baseline(baseline), baseline: baseline)
    guard case .gap(.queueOverflow) = try await mailbox.next() else {
      return XCTFail("Expected byte-budget gap")
    }
    guard case .baseline(let limited) = try await mailbox.next() else {
      return XCTFail("Expected limited baseline")
    }
    XCTAssertEqual(limited.reason, .limit)
    XCTAssertNil(limited.ait)
    mailbox.close()
  }

  func testPendingNPTCannotCrossPresentedRouteChange() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let a = state(1)
    let b = state(2, routeGeneration: 2)
    let reserved = event(2, target: 10, mode: 2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)],
        events: [reserved]))
    _ = try await lease.mailbox.next()
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 6,
        latestState: b,
        states: [.init(sequence: 3, activationMicroseconds: 6, kind: .route, state: b)]))
    _ = try await lease.mailbox.next()
    await coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 10))
    try await noDelivery(lease.mailbox)
    await coordinator.close()
  }

  func testWithdrawnRouteCannotReadmitItsOldEventAfterReacquisition() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let a = state(1)
    let old = event(2, target: 10, mode: 2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)], events: [old]
      ))
    _ = try await lease.mailbox.next()
    let b = state(2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 4, utcLowerMicroseconds: 6,
        latestState: b,
        states: [
          .init(sequence: 3, activationMicroseconds: 4, kind: .route, state: .pending(epoch: 1)),
          .init(sequence: 4, activationMicroseconds: 6, kind: .route, state: b),
        ]))
    _ = try await lease.mailbox.next()
    _ = try await lease.mailbox.next()
    // The native journal can still expose the old record under the same flow/tag mapping.
    await coordinator.accept(
      .init(epoch: 1, receiverSequence: 4, utcLowerMicroseconds: 10, events: [old]))
    try await noDelivery(lease.mailbox)
    await coordinator.close()
  }

  func testMixedSignalsFollowPresentationOrderAcrossStateChanges() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
    let a = state(1)
    let b = state(2)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 1, utcLowerMicroseconds: 1,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 1, kind: .ait, state: a)]))
    _ = try await lease.mailbox.next()
    var receipt = KirinoMMTApplicationSignalReceipt()
    receipt.observation = .init(source: .init(value: 1), acquisition_epoch: 1)
    receipt.service = .init(source: .init(value: 1), value: 1)
    receipt.route_generation = 1
    receipt.tag = 41
    receipt.source_packet = 0xff11
    var frame = MMTApplicationPresentationFrame(
      epoch: 1, receiverSequence: 5, utcLowerMicroseconds: 8,
      latestState: b, states: [.init(sequence: 4, activationMicroseconds: 6, kind: .ait, state: b)],
      events: [event(5, target: 7)])
    frame.viewers = [
      (.init(
        sequence: 2, activationMicroseconds: 3,
        value: .init(
          signal: .init(native: receipt, presentationEpoch: 1), dataEventID: 1, groupID: 1)))
    ]
    frame.unsupported = [
      (.init(
        sequence: 3, activationMicroseconds: 4,
        value: .init(
          signal: .init(native: receipt, presentationEpoch: 1), reason: .nptScale(1), rawTime: 0)))
    ]
    await coordinator.accept(frame)
    guard case .viewerParticipation = try await lease.mailbox.next() else {
      return XCTFail("Viewer at 3 must precede AIT at 6")
    }
    guard case .unsupported = try await lease.mailbox.next() else {
      return XCTFail("Unsupported at 4 must precede AIT at 6")
    }
    guard case .changes = try await lease.mailbox.next() else {
      return XCTFail("Expected AIT at 6")
    }
    guard case .event(let event) = try await lease.mailbox.next() else {
      return XCTFail("Expected event at 7")
    }
    XCTAssertEqual(event.application.wireVersion, 2)
    await coordinator.close()
  }

  func testClockGapDoesNotReplayAnAlreadyDeliveredEvent() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    try await coordinator.setEventSelection(.init(generalTags: [40]))
    let a = state(1)
    let sent = event(2, target: 3)
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 3,
        latestState: a,
        states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)],
        events: [sent]))
    _ = try await lease.mailbox.next()
    _ = try await lease.mailbox.next()
    await coordinator.publishUnavailable(epoch: 1, state: .stale, reason: .evicted)
    guard case .gap(.historyLost) = try await lease.mailbox.next() else {
      return XCTFail("Expected clock gap")
    }
    _ = try await lease.mailbox.next()
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 4,
        latestState: a, events: [sent]))
    _ = try await lease.mailbox.next()  // Current state is proven again.
    await coordinator.accept(
      .init(
        epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 5,
        latestState: a, events: [sent]))
    try await noDelivery(lease.mailbox)
    await coordinator.close()
  }

  func testSuspendedEOFCannotCloseResetOrCancelledLifetime() async throws {
    for resetting in [true, false] {
      let gate = MMTApplicationEOFClockGate()
      let reception = try MMTApplicationReception(onCancel: {})
      reception.attached()
      let lifetime = MMTApplicationPresentationLifetime()
      let coordinator = MMTApplicationPresentationCoordinator(
        reception: reception, lifetime: lifetime,
        clock: { _ in
          await gate.enter()
          return nil
        })
      let lease = try await coordinator.subscribe()
      _ = try await lease.mailbox.next()
      let ending = Task { await coordinator.endPresentation() }
      await gate.waitUntilEntered()
      if resetting {
        lifetime.begin(2)
        await coordinator.resetPresentation(epoch: 2, reception: try .init(onCancel: {}))
      } else {
        lifetime.cancel()
        await coordinator.close()
      }
      await gate.release()
      await ending.value
      XCTAssertFalse(lifetime.atEnd, "Old EOF must not end another lifecycle")
      if resetting {
        try await coordinator.setEventSelection(.init(generalTags: [40]))
        _ = try await lease.mailbox.next()
        _ = try await lease.mailbox.next()
        let next = state(1, epoch: 2)
        await coordinator.accept(
          .init(
            epoch: 2, receiverSequence: 1, utcLowerMicroseconds: 1,
            latestState: next,
            states: [.init(sequence: 1, activationMicroseconds: 1, kind: .ait, state: next)]))
        guard case .changes = try await lease.mailbox.next() else {
          return XCTFail("New generation must stay open")
        }
      }
      await coordinator.close()
    }
  }

}

private actor MMTApplicationEOFClockGate {
  private var entered = false
  private var continuation: CheckedContinuation<Void, Never>?
  func enter() async {
    entered = true
    await withCheckedContinuation { continuation = $0 }
  }
  func waitUntilEntered() async { while !entered { await Task.yield() } }
  func release() {
    continuation?.resume()
    continuation = nil
  }
}
