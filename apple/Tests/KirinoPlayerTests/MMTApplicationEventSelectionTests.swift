// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTApplicationEventSelectionTests: XCTestCase, @unchecked Sendable {
  private struct Fixture: Sendable {
    let coordinator: MMTApplicationPresentationCoordinator
    let lease: MMTApplicationPresentationIteratorLease
    let recording: Bool
    init(recording: Bool, reception: MMTApplicationReception? = nil) async throws {
      self.recording = recording
      coordinator = .init(reception: reception, recording: recording)
      lease = try await coordinator.subscribe()
      _ = try await lease.mailbox.next()
    }
    func state(epoch: UInt64 = 1, acquisition: UInt64 = 1, version: UInt8 = 1)
      -> MMTApplicationPresentationState
    {
      var v = KirinoMMTApplicationStateView()
      let observation = KirinoObservationID(source: .init(value: 1), acquisition_epoch: acquisition)
      v.service = .init(source: observation.source, value: 1)
      v.has_route = true
      v.route.flow_generation = 1
      v.route.event_route_count = 3
      v.route.event_routes.0 = .init(tag: 40, packet: 0xff10)
      v.route.event_routes.1 = .init(tag: 41, packet: 0xff11)
      v.route.event_routes.2 = .init(tag: 43, packet: 0xff13)
      v.has_ait = true
      v.receipt = .init(
        collector_id: 1, request_revision: 1, observation: observation,
        service: v.service, ait_incarnation: UInt64(version), wire_version: version,
        completion_offset: 1)
      return .init(
        native: v, observation: observation, presentationEpoch: epoch, recording: recording)
    }
    func event(
      _ sequence: UInt64, tag: UInt8 = 40, target: Int64?, npt: Bool = true,
      acquisition: UInt64 = 1
    ) -> MMTApplicationPresentationEventCandidate {
      var v = KirinoMMTApplicationEventView()
      v.receipt.incarnation = sequence
      v.receipt.tag = tag
      v.receipt.route_generation = 1
      v.receipt.source_packet = tag == 40 ? 0xff10 : tag == 41 ? 0xff11 : 0xff13
      v.receipt.observation = .init(source: .init(value: 1), acquisition_epoch: acquisition)
      v.receipt.service = .init(source: .init(value: 1), value: 1)
      v.time_mode = npt ? 2 : 0
      return .init(
        payload: .init(v), activationMicroseconds: 3, targetMicroseconds: target, unsupported: nil)
    }
    func begin(_ events: [MMTApplicationPresentationEventCandidate], receiver: UInt64) async throws
    {
      let a = state()
      await coordinator.accept(
        .init(
          epoch: 1, receiverSequence: receiver, utcLowerMicroseconds: 3,
          latestState: a,
          states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: a)],
          events: events))
      _ = try await lease.mailbox.next()
    }
  }
  private func nextEvent(
    _ mailbox: MMTApplicationPresentationMailbox,
    file: StaticString = #filePath, line: UInt = #line
  ) async throws -> MMTApplicationEvent {
    let value = try await withThrowingTaskGroup(of: MMTApplicationPresentationDelivery?.self) {
      group in
      group.addTask { try await mailbox.next() }
      group.addTask {
        try await Task.sleep(for: .seconds(1))
        return nil
      }
      let result = try await group.next() ?? nil
      group.cancelAll()
      return result
    }
    guard case .event(let event) = value else {
      XCTFail("Expected a selected event, got \(String(describing: value))", file: file, line: line)
      throw MMTApplicationDataError.timedOut
    }
    return event
  }
  private func noEvent(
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
      let result = try await group.next() ?? nil
      group.cancelAll()
      return result
    }
    XCTAssertNil(value, file: file, line: line)
  }
  func testEquivalentSelectionKeepsPendingAndFiredEvents() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      let selection = MMTApplicationEventSelection(generalTags: [40], nptReferenceTag: 41)
      try await f.coordinator.setEventSelection(selection)
      let sent = f.event(2, target: 3, npt: false)
      let waiting = f.event(3, target: 6)
      try await f.begin([sent, waiting], receiver: 5)
      let first = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(first.signal.incarnation, 2)
      try await f.coordinator.setEventSelection(selection)
      await f.coordinator.accept(.init(epoch: 1, receiverSequence: 5, utcLowerMicroseconds: 6))
      let next = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(next.signal.incarnation, 3)
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: 5, utcLowerMicroseconds: 7,
          events: [sent, waiting, f.event(4, target: 7)]))
      let later = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(later.signal.incarnation, 4)
      try await noEvent(f.lease.mailbox)
    }
  }
  func testAddingTagKeepsContinuingPendingAndFiredEvents() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
      let waiting = f.event(2, target: 6)
      let oldNewTag = f.event(3, tag: 41, target: 5)
      let sent = f.event(4, target: 3, npt: false)
      try await f.begin([waiting, oldNewTag, sent], receiver: 10)
      let first = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(first.signal.incarnation, 4)
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 43))
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: 11, utcLowerMicroseconds: 6,
          events: [oldNewTag, sent, f.event(11, tag: 41, target: 6)]))
      let a = try await nextEvent(f.lease.mailbox)
      let b = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual([a.signal.incarnation, b.signal.incarnation], [2, 11])
      try await noEvent(f.lease.mailbox)
    }
  }
  func testRemovingTagCancelsOnlyThatTagsPendingEvents() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 43))
      let kept = f.event(2, target: 6)
      let removed = f.event(3, tag: 41, target: 6)
      try await f.begin([kept, removed], receiver: 3)
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
      await f.coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 6))
      let value = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(value.signal.incarnation, 2)
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 7, events: [kept, removed]))
      try await noEvent(f.lease.mailbox)
    }
  }
  func testReaddedTagStartsAtNewCursorWithoutCancellingContinuingTag() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 43))
      let kept = f.event(2, target: 8)
      let removed = f.event(3, tag: 41, target: 7)
      try await f.begin([kept, removed], receiver: 3)
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
      let missed = f.event(5, tag: 41, target: 9)
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 6, utcLowerMicroseconds: 4, events: [missed]))
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 43))
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: 7, utcLowerMicroseconds: 7,
          events: [removed, missed, f.event(7, tag: 41, target: 7)]))
      let added = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(added.signal.incarnation, 7)
      await f.coordinator.accept(.init(epoch: 1, receiverSequence: 7, utcLowerMicroseconds: 8))
      let continuing = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(continuing.signal.incarnation, 2)
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 7, utcLowerMicroseconds: 10, events: [removed, missed]))
      try await noEvent(f.lease.mailbox)
    }
  }
  func testReferenceChangeInvalidatesOldNPTTimeWithoutDroppingEvent() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
      try await f.begin([f.event(2, target: 5), f.event(3, target: 6, npt: false)], receiver: 3)
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
      await f.coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 5))
      try await noEvent(f.lease.mailbox)
      let retimed = f.event(2, target: 8)
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 6, events: [retimed]))
      let immediate = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(immediate.signal.incarnation, 3)
      try await noEvent(f.lease.mailbox)
      await f.coordinator.accept(.init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 8))
      let value = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(value.signal.incarnation, 2)
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 9, events: [retimed]))
      try await noEvent(f.lease.mailbox)
    }
  }
  func testSelectionDeltaPreservesClockGapDeduplication() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40]))
      let sent = f.event(2, target: 3, npt: false)
      try await f.begin([sent], receiver: 2)
      _ = try await nextEvent(f.lease.mailbox)
      await f.coordinator.publishUnavailable(epoch: 1, state: .stale, reason: .evicted)
      _ = try await f.lease.mailbox.next()
      _ = try await f.lease.mailbox.next()
      await f.coordinator.accept(
        .init(epoch: 1, receiverSequence: 2, utcLowerMicroseconds: 4, latestState: f.state()))
      _ = try await f.lease.mailbox.next()
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41]))
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: 3, utcLowerMicroseconds: 5,
          events: [sent, f.event(3, tag: 41, target: 5, npt: false)]))
      let value = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(value.signal.incarnation, 3)
      try await noEvent(f.lease.mailbox)
    }
  }
  func testAddedTagStartsAtReceiverCursorAheadOfPresentation() async throws {
    for recording in [false, true] {
      let source = try MMTSelectionReceiver()
      let f = try await Fixture(recording: recording, reception: source.reception)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
      let initial = try source.read(recording: recording)
      try source.feed(
        source.fixture.media(groups: 4..<5) + source.fixture.application(version: 1, sequence: 1)
          + source.fixture.event(group: 4))
      let received = try source.read(recording: recording)
      let waiting = try XCTUnwrap(source.events(after: initial.cursor).first)
      let state = received.state
      let ait = try XCTUnwrap(state.ait)
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: received.cursor.sequence, utcLowerMicroseconds: 3,
          latestState: state,
          states: [
            .init(
              sequence: ait.receipt.incarnation,
              activationMicroseconds: 3, kind: .ait, state: state)
          ], events: [waiting]))
      _ = try await f.lease.mailbox.next()

      try source.feed(source.fixture.event(group: 5, tag: 41))
      let ahead = try source.read(recording: recording)
      let past = try XCTUnwrap(source.events(after: received.cursor).first)
      XCTAssertGreaterThan(ahead.cursor.sequence, received.cursor.sequence)
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 41))
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: ahead.cursor.sequence,
          utcLowerMicroseconds: 10, events: [past]))
      let continuing = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(continuing.signal.incarnation, waiting.sequence)
      try await noEvent(f.lease.mailbox)

      try source.feed(source.fixture.event(group: 7, tag: 41))
      let fresh = try XCTUnwrap(source.events(after: ahead.cursor).first)
      await f.coordinator.accept(
        .init(
          epoch: 1, receiverSequence: fresh.sequence,
          utcLowerMicroseconds: 11, events: [fresh]))
      let added = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(added.signal.incarnation, fresh.sequence)
      try await noEvent(f.lease.mailbox)
    }
  }
  func testPresentationOnlyResetRetainsOwnedPendingAndSubscriptionHistory() async throws {
    let f = try await Fixture(recording: false)
    defer { Task { await f.coordinator.close() } }
    try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
    try await f.begin([f.event(3, target: 8, npt: false)], receiver: 15)
    try await f.coordinator.setEventSelection(.init(generalTags: [40, 41], nptReferenceTag: 43))
    let sent = f.event(18, target: 4, npt: false)
    await f.coordinator.accept(
      .init(epoch: 1, receiverSequence: 20, utcLowerMicroseconds: 4, events: [sent]))
    _ = try await nextEvent(f.lease.mailbox)
    var evicted = MMTApplicationPresentationFrame(
      epoch: 1, receiverSequence: 20, utcLowerMicroseconds: 5)
    evicted.projectedSequence = 20
    evicted.evictedThrough = 10
    await f.coordinator.accept(evicted)
    await f.coordinator.resetPresentation(epoch: 2, retainingReception: true)
    _ = try await f.lease.mailbox.next()
    _ = try await f.lease.mailbox.next()
    let latest = f.state(epoch: 2)
    var next = MMTApplicationPresentationFrame(
      epoch: 2, receiverSequence: 20, utcLowerMicroseconds: 6,
      latestState: latest,
      states: [
        .init(sequence: 1, activationMicroseconds: 1, kind: .route, state: .pending(epoch: 2)),
        .init(sequence: 2, activationMicroseconds: 2, kind: .ait, state: latest),
      ],
      events: [sent, f.event(14, tag: 41, target: 6)])
    next.projectedSequence = 20
    next.evictedThrough = 10
    await f.coordinator.accept(next)
    _ = try await f.lease.mailbox.next()  // Effective state is proven in the new scope.
    try await noEvent(f.lease.mailbox)
    // No journal entry exists for event 3 now; its owned payload must survive
    // and the new effective route must retain its delivery.
    await f.coordinator.accept(.init(epoch: 2, receiverSequence: 20, utcLowerMicroseconds: 8))
    let value = try await nextEvent(f.lease.mailbox)
    XCTAssertEqual(value.signal.incarnation, 3)
  }
  func testPresentationOnlyResetReevaluatesNPTWithNewTiming() async throws {
    let f = try await Fixture(recording: false)
    defer { Task { await f.coordinator.close() } }
    try await f.coordinator.setEventSelection(.init(generalTags: [40], nptReferenceTag: 43))
    try await f.begin([f.event(2, target: 5)], receiver: 2)
    await f.coordinator.resetPresentation(epoch: 2, retainingReception: true)
    _ = try await f.lease.mailbox.next()
    _ = try await f.lease.mailbox.next()
    await f.coordinator.accept(
      .init(
        epoch: 2, receiverSequence: 2, utcLowerMicroseconds: 5,
        latestState: f.state(epoch: 2)))
    _ = try await f.lease.mailbox.next()
    try await noEvent(f.lease.mailbox)
    await f.coordinator.accept(
      .init(
        epoch: 2, receiverSequence: 2, utcLowerMicroseconds: 6,
        events: [f.event(2, target: 8)]))
    try await noEvent(f.lease.mailbox)
    await f.coordinator.accept(.init(epoch: 2, receiverSequence: 2, utcLowerMicroseconds: 8))
    let value = try await nextEvent(f.lease.mailbox)
    XCTAssertEqual(value.signal.incarnation, 2)
  }
  func testSeekAndAcquisitionChangeStillInvalidateOldEvents() async throws {
    for recording in [false, true] {
      let f = try await Fixture(recording: recording)
      defer { Task { await f.coordinator.close() } }
      try await f.coordinator.setEventSelection(.init(generalTags: [40]))
      try await f.begin([f.event(2, target: 6)], receiver: 2)
      let old = try XCTUnwrap(f.state().ait?.receipt)
      try await f.coordinator.setEventSelection(.init(generalTags: [40, 41]))
      await f.coordinator.resetPresentation(epoch: 2)
      inputAssertFalse(await f.coordinator.isCurrent(old))
      _ = try await f.lease.mailbox.next()
      _ = try await f.lease.mailbox.next()
      let afterSeek = f.state(epoch: 2, acquisition: 2)
      let fresh = f.event(2, tag: 41, target: 7, acquisition: 2)
      await f.coordinator.accept(
        .init(
          epoch: 2, receiverSequence: 2, utcLowerMicroseconds: 3,
          latestState: afterSeek,
          states: [.init(sequence: 1, activationMicroseconds: 3, kind: .ait, state: afterSeek)],
          events: [f.event(2, target: 6), fresh]))
      _ = try await f.lease.mailbox.next()
      await f.coordinator.accept(.init(epoch: 2, receiverSequence: 2, utcLowerMicroseconds: 7))
      let value = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(value.signal.tag, 41)
      let pending = f.event(4, target: 12, acquisition: 2)
      await f.coordinator.accept(
        .init(epoch: 2, receiverSequence: 4, utcLowerMicroseconds: 8, events: [pending]))
      let acquired = f.state(epoch: 2, acquisition: 3, version: 2)
      await f.coordinator.accept(
        .init(
          epoch: 2, receiverSequence: 5, utcLowerMicroseconds: 9,
          latestState: acquired,
          states: [.init(sequence: 5, activationMicroseconds: 9, kind: .ait, state: acquired)]))
      guard case .gap(.acquisitionChanged) = try await f.lease.mailbox.next() else {
        return XCTFail("Expected acquisition gap")
      }
      _ = try await f.lease.mailbox.next()
      _ = try await f.lease.mailbox.next()
      await f.coordinator.accept(
        .init(
          epoch: 2, receiverSequence: 6, utcLowerMicroseconds: 12,
          events: [pending, fresh, f.event(6, target: 12, acquisition: 3)]))
      let next = try await nextEvent(f.lease.mailbox)
      XCTAssertEqual(next.signal.incarnation, 6)
      try await noEvent(f.lease.mailbox)
    }
  }
}

private final class MMTSelectionReceiver: @unchecked Sendable {
  let fixture = MMTApplicationLiveFixture(entry: .broadcast, presentationSignals: true)
  let reception: MMTApplicationReception
  private let analysis: OpaquePointer
  private var offset: UInt64 = 0
  init() throws {
    reception = try .init(onCancel: {})
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    config.transport = KIRINO_TRANSPORT_MMT
    var handle: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &handle), KIRINO_OK)
    analysis = try XCTUnwrap(handle)
    try feed(fixture.initial)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
    let si = try XCTUnwrap(snapshot)
    defer { kirino_si_snapshot_release(si) }
    let service = try XCTUnwrap(kirino_si_snapshot_view(si)?.pointee.services?.pointee.id)
    XCTAssertEqual(
      kirino_analysis_set_mmt_application_data(analysis, reception.handle, service), KIRINO_OK)
    reception.attached()
  }
  deinit { kirino_analysis_destroy(analysis) }
  func feed(_ data: Data) throws {
    let status = data.withUnsafeBytes {
      kirino_analysis_feed(analysis, $0.bindMemory(to: UInt8.self).baseAddress, $0.count, offset)
    }
    guard status == KIRINO_OK else { throw MMTApplicationDataError(status) }
    offset += UInt64(data.count)
  }
  func read(recording: Bool) throws -> (
    cursor: KirinoMMTApplicationCursor, state: MMTApplicationPresentationState
  ) {
    var page: OpaquePointer?
    XCTAssertEqual(kirino_mmt_application_data_read(reception.handle, nil, &page), KIRINO_OK)
    let owned = try XCTUnwrap(page)
    defer { kirino_mmt_application_page_release(owned) }
    let view = try XCTUnwrap(kirino_mmt_application_page_view(owned)?.pointee)
    return (
      view.next,
      .init(
        native: view.baseline, observation: view.next.observation,
        presentationEpoch: 1, recording: recording)
    )
  }
  func events(after cursor: KirinoMMTApplicationCursor) throws
    -> [MMTApplicationPresentationEventCandidate]
  {
    var cursor = cursor
    var page: OpaquePointer?
    XCTAssertEqual(kirino_mmt_application_data_read(reception.handle, &cursor, &page), KIRINO_OK)
    let owned = try XCTUnwrap(page)
    defer { kirino_mmt_application_page_release(owned) }
    let view = try XCTUnwrap(kirino_mmt_application_page_view(owned)?.pointee)
    return nativeValues(view.changes, view.change_count).compactMap { change in
      guard let event = change.event?.pointee else { return nil }
      return .init(
        payload: .init(event), activationMicroseconds: 3, targetMicroseconds: 10, unsupported: nil)
    }
  }
}
