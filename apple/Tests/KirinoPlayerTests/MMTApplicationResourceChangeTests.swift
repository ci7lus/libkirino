// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTApplicationResourceChangeTests: XCTestCase, @unchecked Sendable {
  private func state(_ generation: UInt64?, epoch: UInt64 = 1) -> MMTApplicationPresentationState {
    var value = KirinoMMTApplicationStateView()
    let observation = KirinoObservationID(source: .init(value: 1), acquisition_epoch: 1)
    value.service = .init(source: observation.source, value: 1)
    value.has_ait = true
    value.receipt = .init(
      collector_id: 1, request_revision: 1, observation: observation,
      service: value.service, ait_incarnation: 1, wire_version: 1, completion_offset: 1)
    guard let generation else {
      return .init(
        native: value, observation: observation, presentationEpoch: epoch, recording: false)
    }
    var directory = KirinoMMTApplicationDirectoryView()
    directory.scope = .init(
      collector_id: 1, request_revision: 1, observation: observation,
      service: value.service, dt_incarnation: 1, directory_incarnation: generation,
      directory_index: 0)
    return withUnsafePointer(to: &directory) {
      value.directories = $0
      value.directory_count = 1
      return .init(
        native: value, observation: observation, presentationEpoch: epoch, recording: false)
    }
  }
  private func accept(
    _ state: MMTApplicationPresentationState, revision: UInt64,
    on coordinator: MMTApplicationPresentationCoordinator
  ) async {
    var frame = MMTApplicationPresentationFrame(
      epoch: state.presentationEpoch, receiverSequence: 1,
      utcLowerMicroseconds: 100, latestState: state)
    frame.resourceRevision = revision
    await coordinator.accept(frame)
  }
  private func next(_ mailbox: MMTApplicationPresentationMailbox) async throws
    -> MMTApplicationPresentationDelivery?
  {
    try await withThrowingTaskGroup(of: MMTApplicationPresentationDelivery?.self) { group in
      group.addTask { try await mailbox.next() }
      group.addTask {
        try await Task.sleep(for: .milliseconds(50))
        return nil
      }
      defer { group.cancelAll() }
      return try await group.next() ?? nil
    }
  }
  private func changes(_ mailbox: MMTApplicationPresentationMailbox) async throws
    -> [MMTApplicationDirectoryResourceChange]
  {
    while let delivery = try await next(mailbox) {
      if case .resourcesChanged(let changes) = delivery { return changes }
    }
    XCTFail("Expected a resource revision")
    throw MMTApplicationDataError.timedOut
  }
  func testProgressAndClockGapNeverWithdrawContinuingScope() async throws {
    for recording in [false, true] {
      let coordinator = MMTApplicationPresentationCoordinator(recording: recording)
      let lease = try await coordinator.subscribe()
      _ = try await lease.mailbox.next()
      let first = state(1)
      let scope = try XCTUnwrap(first.directories.first?.scope)
      await accept(first, revision: 1, on: coordinator)
      var received = try await changes(lease.mailbox)
      XCTAssertEqual(received, [.updated(scope: scope, revision: 1)])
      await accept(first, revision: 2, on: coordinator)
      received = try await changes(lease.mailbox)
      XCTAssertEqual(received, [.updated(scope: scope, revision: 2)])
      await coordinator.publishUnavailable(epoch: 1, reason: .noClock)
      while let delivery = try await next(lease.mailbox) {
        if case .resourcesChanged = delivery { XCTFail("Clock uncertainty is not removal") }
      }
      await accept(first, revision: 3, on: coordinator)
      received = try await changes(lease.mailbox)
      XCTAssertEqual(received, [.updated(scope: scope, revision: 3)])
      let replacement = state(2)
      let replacementScope = try XCTUnwrap(replacement.directories.first?.scope)
      await accept(replacement, revision: 1, on: coordinator)
      received = try await changes(lease.mailbox)
      XCTAssertEqual(
        received, [.withdrawn(scope: scope), .updated(scope: replacementScope, revision: 1)])
      await accept(state(nil), revision: 0, on: coordinator)
      received = try await changes(lease.mailbox)
      XCTAssertEqual(received, [.withdrawn(scope: replacementScope)])
      await coordinator.close()
    }
  }
  func testEpochRevalidationDoesNotWithdrawHistoricalScopes() async throws {
    let coordinator = MMTApplicationPresentationCoordinator()
    let lease = try await coordinator.subscribe()
    _ = try await lease.mailbox.next()
    await accept(state(1), revision: 1, on: coordinator)
    _ = try await changes(lease.mailbox)
    await coordinator.resetPresentation(epoch: 2, retainingReception: true)
    let latest = state(2, epoch: 2)
    let scope = try XCTUnwrap(latest.directories.first?.scope)
    var frame = MMTApplicationPresentationFrame(
      epoch: 2, receiverSequence: 3,
      utcLowerMicroseconds: 100, latestState: latest,
      states: [
        .init(sequence: 1, activationMicroseconds: 1, kind: .directory, state: state(1, epoch: 2))
      ])
    frame.resourceRevision = 7
    await coordinator.accept(frame)
    let received = try await changes(lease.mailbox)
    XCTAssertEqual(received, [.updated(scope: scope, revision: 7)])
    await coordinator.close()
  }
  func testMailboxCoalescesProgressAndBoundsLargeResourceDeliveries() async throws {
    let value = state(1)
    let scope = try XCTUnwrap(value.directories.first?.scope)
    let mailbox = MMTApplicationPresentationMailbox(capacity: 2, byteCapacity: 2048)
    for revision in UInt64(1)...100 {
      mailbox.enqueue(
        .resourcesChanged([.updated(scope: scope, revision: revision)]), baseline: value)
    }
    guard case .resourcesChanged(let received) = try await mailbox.next() else {
      return XCTFail("Expected coalesced progress")
    }
    XCTAssertEqual(received, [.updated(scope: scope, revision: 100)])
    let large = (0..<100).map {
      MMTApplicationDirectoryResourceChange.updated(scope: scope, revision: UInt64($0))
    }
    mailbox.enqueue(.resourcesChanged(large), baseline: value)
    guard case .gap(.queueOverflow) = try await mailbox.next() else {
      return XCTFail("Expected byte limit resync")
    }
    guard case .baseline = try await mailbox.next() else {
      return XCTFail("Expected fresh baseline")
    }
    mailbox.close()
  }
}
