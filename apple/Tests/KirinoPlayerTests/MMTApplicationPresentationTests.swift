// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTApplicationPresentationTests: XCTestCase, @unchecked Sendable {
  private func state(_ version: UInt8, epoch: UInt64 = 1) -> MMTApplicationPresentationState {
    var view = KirinoMMTApplicationStateView()
    let observation = KirinoObservationID(source: .init(value: 1), acquisition_epoch: 1)
    view.service = .init(source: .init(value: 1), value: 1)
    view.has_route = true
    view.route.flow_generation = 1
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

}
