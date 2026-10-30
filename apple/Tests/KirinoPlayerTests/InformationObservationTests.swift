// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private actor ObservationOwner {
  var state = InformationObservationState()
  func observe(_ interests: Set<InformationInterest>, scope: InformationScope) throws
    -> InformationObservation
  {
    let id = try state.register(interests: interests, scope: scope)
    return InformationObservation(
      next: { [weak self] in try await self?.next(id) },
      cancel: { [weak self] in await self?.cancel(id) })
  }
  func next(_ id: UUID) async throws -> InformationDelivery? {
    try await withTaskCancellationHandler {
      if Task.isCancelled {
        state.cancel(id: id)
        return nil
      }
      if let value = try state.take(id: id) { return value }
      guard state.contains(id) else { return nil }
      return try await withCheckedThrowingContinuation { continuation in
        do { try state.park(id: id, waiter: continuation) } catch {
          continuation.resume(throwing: error)
        }
      }
    } onCancel: {
      Task { await self.cancel(id) }
    }
  }
  func commit(_ scope: InformationScope, _ values: [InformationValue]) {
    state.commit(scope: scope, values: values)
  }
  func cancel(_ id: UUID) { state.cancel(id: id) }
  var count: Int { state.count }
}
private actor CancellationGate {
  private var waiter: CheckedContinuation<Void, Never>?
  func wait() async { await withCheckedContinuation { waiter = $0 } }
  func release() {
    waiter?.resume()
    waiter = nil
  }
}

final class InformationObservationTests: XCTestCase, @unchecked Sendable {
  private let scope = InformationScope(
    sourceID: PlaybackSourceID(value: 1), generation: 1, epoch: 1, acquisitionEpoch: 1)
  private func input(_ state: InformationState) -> InformationValue {
    .input(
      SemanticInformation.input(
        .init(
          stamp: .init(), state: state, format: nil,
          capabilities: nil, recordingTime: nil, recordingStart: .unobserved,
          selection: .init(.init()))))
  }
  private func tracks(_ state: InformationState) -> InformationValue {
    .tracks(
      SemanticInformation.tracks(
        .init(
          observation: nil, revision: 0, tracks: [],
          audioSelection: .initial, videoSelection: .initialVideo, state: state), contents: []))
  }
  private func progress(_ seconds: Int64) -> InformationValue {
    var tracker = PlaybackPositionTracker()
    return .progress(
      tracker.update(
        clock: .init(value: seconds, timescale: 1), sample: nil,
        origin: .unobserved, capabilities: nil,
        scope: .init(
          source: scope.sourceID, generation: scope.generation, epoch: scope.epoch,
          nativeEpoch: 1, trackRevision: 1, kind: .video), state: .playing))
  }
  func testTracksThenProgressAreBothReturned() async throws {
    let owner = ObservationOwner()
    let observation = try await owner.observe([.tracks, .progress], scope: scope)
    await owner.commit(scope, [tracks(.unobserved), progress(1)])
    var iterator = observation.makeAsyncIterator()
    let baseline = try await iterator.next()
    guard case .baseline = baseline else { return XCTFail("missing baseline") }
    await owner.commit(scope, [tracks(.available)])
    await owner.commit(scope, [progress(2)])
    let next = try await iterator.next()
    XCTAssertEqual(Set(next?.values.map(\.interest) ?? []), [.tracks, .progress])
    await observation.cancel()
  }
  func testReturnToLastConsumedValueIsSilent() async throws {
    var state = InformationObservationState()
    let id = try state.register(interests: [.input], scope: scope)
    state.commit(scope: scope, values: [input(.available)])
    XCTAssertNotNil(try state.take(id: id))
    state.commit(scope: scope, values: [input(.partial)])
    state.commit(scope: scope, values: [input(.available)])
    XCTAssertNil(try state.take(id: id))
    state.commit(scope: scope, values: [input(.absent)])
    XCTAssertNotNil(try state.take(id: id))
    state.cancel(id: id)
  }
  func testRegistrationResetAndCancellationAreAtomic() async throws {
    let owner = ObservationOwner()
    let observation = try await owner.observe([.input], scope: scope)
    await owner.commit(scope, [input(.available)])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    let reset = InformationScope(
      sourceID: scope.sourceID, generation: 2, epoch: 2, acquisitionEpoch: 2)
    await owner.commit(reset, [input(.available)])
    let changed = try await iterator.next()
    guard case .baseline(let value) = changed else { return XCTFail("reset must be baseline") }
    XCTAssertEqual(value.scope, reset)
    let task = Task { try await iterator.next() }
    task.cancel()
    let end = try await task.value
    XCTAssertNil(end)
    let count = await owner.count
    XCTAssertEqual(count, 0)
  }
  func testEightSlotsConcurrentNextAndBudgetRelease() async throws {
    let owner = ObservationOwner()
    var held: [InformationObservation] = []
    for _ in 0..<8 { held.append(try await owner.observe([.input], scope: scope)) }
    do {
      _ = try await owner.observe([.input], scope: scope)
      XCTFail("ninth subscription accepted")
    } catch { XCTAssertEqual(error as? InformationObservationFailure, .subscriberLimit) }
    var first = held[0].makeAsyncIterator()
    var duplicate = held[0].makeAsyncIterator()
    do {
      _ = try await duplicate.next()
      XCTFail("duplicate iterator accepted")
    } catch { XCTAssertEqual(error as? InformationObservationFailure, .concurrentIteration) }
    await held[0].cancel()
    let cancelled = try await first.next()
    XCTAssertNil(cancelled)
    let replacement = try await owner.observe([.input], scope: scope)
    await replacement.cancel()
    for value in held { await value.cancel() }
    let count = await owner.count
    XCTAssertEqual(count, 0)
  }
  func testResetDropsUnrequestedAndOldValues() throws {
    var state = InformationObservationState()
    let id = try state.register(interests: [.input], scope: scope)
    state.commit(scope: scope, values: [input(.available), tracks(.available)])
    XCTAssertEqual(try state.take(id: id)?.values.count, 1)
    let new = InformationScope(sourceID: nil, generation: 2, epoch: 2, acquisitionEpoch: 0)
    state.commit(scope: new, values: [])
    XCTAssertNil(try state.take(id: id))
    state.commit(scope: new, values: [input(.unobserved)])
    XCTAssertEqual(try state.take(id: id)?.scope, new)
    state.cancel(id: id)
    XCTAssertTrue(state.interests.isEmpty)
  }
  func testCancellingReleasesRetainedContentBudget() throws {
    var config = KirinoAnalysisConfig()
    var raw: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &raw), KIRINO_OK)
    let analysis = try XCTUnwrap(raw)
    defer { kirino_analysis_destroy(analysis) }
    var fixture = InformationFixture()
    fixture.headers()
    fixture.events()
    XCTAssertEqual(fixture.feed(analysis, offset: 0), KIRINO_OK)
    var handle: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &handle), KIRINO_OK)
    let snapshot = try XCTUnwrap(handle)
    defer { kirino_si_snapshot_release(snapshot) }
    let before = kirino_si_available_copied_bytes(snapshot)
    var state = InformationObservationState()
    let id = try state.register(interests: [.services], scope: scope)
    do {
      let converted = SIValueProjector.services(snapshot)
      state.commit(scope: scope, values: [.services(SemanticInformation.services(converted))])
      XCTAssertNotNil(try state.take(id: id))
    }
    XCTAssertLessThan(kirino_si_available_copied_bytes(snapshot), before)
    state.cancel(id: id)
    XCTAssertEqual(kirino_si_available_copied_bytes(snapshot), before)
    XCTAssertEqual(state.retainedDomainCount, 0)
  }
  func testRepeatedCancelWaitsForSlotRelease() async {
    let entered = expectation(description: "cancellation entered owner")
    let premature = expectation(description: "second cancel returned before slot release")
    premature.isInverted = true
    let gate = CancellationGate()
    let observation = InformationObservation(
      next: { nil },
      cancel: {
        entered.fulfill()
        await gate.wait()
      })
    let first = Task { await observation.cancel() }
    await fulfillment(of: [entered], timeout: 1)
    let second = Task {
      await observation.cancel()
      premature.fulfill()
    }
    await fulfillment(of: [premature], timeout: 0.05)
    await gate.release()
    await first.value
    await second.value
  }
}
