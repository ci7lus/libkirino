// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class BroadcastEventTests: XCTestCase, @unchecked Sendable {
  private final class ClockBox: @unchecked Sendable {
    private let lock = NSLock()
    private var value: BroadcastPresentationClock
    init(_ value: BroadcastPresentationClock) { self.value = value }
    private var reads = 0
    var readCount: Int { lock.withLock { reads } }
    func current() -> BroadcastPresentationClock {
      lock.withLock {
        reads += 1
        return value
      }
    }
    func advanceOffset() { lock.withLock { value.sourceOffset = UInt64.max } }
    func replace(_ clock: BroadcastPresentationClock) { lock.withLock { value = clock } }
  }
  private final class DeliveryReceipt: @unchecked Sendable {
    private let lock = NSLock()
    private var completed = false
    var isComplete: Bool { lock.withLock { completed } }
    func complete() { lock.withLock { completed = true } }
  }
  private let observation = AcquisitionIdentity(
    KirinoObservationID(source: .init(value: 42), acquisition_epoch: 1))
  private func clock(_ seconds: Int64, paused: Bool = false, offset: UInt64 = 100)
    -> BroadcastPresentationClock
  {
    .init(
      observation: observation, presentationEpoch: 3,
      service: .init(KirinoServiceID(source: .init(value: 42), value: 100)),
      position: .init(value: seconds, timescale: 1, epoch: 3), sourceOffset: offset,
      recordingPosition: .init(value: seconds, timescale: 1),
      stc90kHz: UInt64(seconds * 90000),
      utcLower: .init(value: 1_000 + seconds, timescale: 1),
      utcUpper: .init(value: 1_000 + seconds, timescale: 1), paused: paused)
  }
  private func event(
    _ sequence: UInt64 = 1,
    time: BroadcastEventTime = .recordingPosition(.init(value: 10, timescale: 1)),
    offset: UInt64 = 50
  ) -> ObservedBroadcastEvent {
    .init(
      observation: observation,
      service: .init(KirinoServiceID(source: .init(value: 42), value: 100)),
      componentTag: 0x40, pid: 0x150, groupID: 1, dataEventID: 0, version: 1,
      descriptorOrdinal: 0, sequence: sequence, sourceOffset: offset,
      completionSourceOffset: offset, time: time, messageType: 0, messageID: 1,
      privateBytes: Data(), npt: nil)
  }
  func testTypedAnchorsAndPause() throws {
    var timeline = BroadcastEventTimeline(
      observation: observation, presentationEpoch: 3, subscriptionEpoch: 1)
    try timeline.append([event()])
    XCTAssertEqual(timeline.advance(clock(9)).count, 0)
    XCTAssertEqual(timeline.advance(clock(10, paused: true)).count, 0)
    XCTAssertEqual(timeline.advance(clock(10)).count, 1)
    XCTAssertEqual(timeline.advance(clock(11)).count, 0)
    try timeline.append([event(2, time: .immediate, offset: 120)])
    XCTAssertEqual(timeline.advance(clock(11, offset: 119)).count, 0)
    XCTAssertEqual(timeline.advance(clock(11, offset: 120)).count, 1)
    try timeline.append([event(3, time: .unknown(mode: 7, raw: 123))])
    XCTAssertEqual(timeline.advance(clock(20)).count, 0)
  }
  func testNPTMappingAndBroadcastTimeAreDistinct() throws {
    let nptEvent = event(time: .npt((1 << 33) - 100))
    let scope = BroadcastNPTScope(nptEvent)
    let fixed = BroadcastNPTReference(
      contentID: 0, postDiscontinuity: false, stcReference90kHz: 900000, nptReference: -100,
      scaleNumerator: 0, scaleDenominator: 1)
    XCTAssertEqual(
      BroadcastEventProjector.due(nptEvent, clock: clock(11), references: [scope: [0: fixed]]), .due
    )
    let broken = BroadcastNPTReference(
      contentID: 0, postDiscontinuity: false, stcReference90kHz: 0, nptReference: 0,
      scaleNumerator: 1, scaleDenominator: 0)
    XCTAssertEqual(
      BroadcastEventProjector.due(nptEvent, clock: clock(11), references: [scope: [0: broken]]),
      .unsupported)
    let discontinuity = BroadcastNPTReference(
      contentID: 0, postDiscontinuity: true, stcReference90kHz: 0, nptReference: 0,
      scaleNumerator: 1, scaleDenominator: 1)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        nptEvent, clock: clock(11), references: [scope: [0: discontinuity]]), .pending)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        event(time: .broadcastUTC(.init(value: 1010, timescale: 1))), clock: clock(9),
        references: [:]), .pending)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        event(time: .broadcastUTC(.init(value: 1010, timescale: 1))), clock: clock(10),
        references: [:]), .due)
  }
  func testPrerollResyncAndOldEpoch() throws {
    var timeline = BroadcastEventTimeline(
      observation: observation, presentationEpoch: 3, subscriptionEpoch: 1)
    timeline.establishCut(clock(10))
    try timeline.append([event(1, time: .immediate, offset: 20), event(2, offset: 120)])
    XCTAssertTrue(timeline.advance(clock(11)).isEmpty)
    XCTAssertEqual(timeline.advance(clock(12, offset: 120)).map(\.event.sequence), [2])
    var old = clock(12)
    old.presentationEpoch = 4
    try timeline.append([event(3, offset: 130)])
    XCTAssertTrue(timeline.advance(old).isEmpty)
  }
  func testSlowMailboxOverflowDoesNotAffectFastSubscriber() async throws {
    let slow = BroadcastEventMailbox(capacity: 2, byteCapacity: 4096)
    let fast = BroadcastEventMailbox(capacity: 2, byteCapacity: 4096)
    for i in 1...4 {
      let delivery = BroadcastEventDelivery.events([
        .init(event: event(UInt64(i)), presentationEpoch: 3, subscriptionEpoch: 1)
      ])
      slow.enqueue(delivery)
      fast.enqueue(delivery)
      guard case .events(let values)? = try await fast.next() else {
        return XCTFail("fast subscriber lost delivery")
      }
      XCTAssertEqual(values.first?.event.sequence, UInt64(i))
    }
    guard case .gap(let gap)? = try await slow.next() else {
      return XCTFail("missing sticky gap")
    }
    XCTAssertEqual(gap.reasons & UInt32(KIRINO_BROADCAST_GAP_OVERFLOW), 1)
    slow.enqueue(.events([.init(event: event(5), presentationEpoch: 3, subscriptionEpoch: 1)]))
    XCTAssertTrue(slow.requiresResynchronization)
    try slow.resynchronize()
    XCTAssertFalse(slow.requiresResynchronization)
    slow.cancel()
    fast.cancel()
  }
  func testCancelledWaitDoesNotConsumeLaterWake() async throws {
    let mailbox = BroadcastEventMailbox(capacity: 2, byteCapacity: 4096)
    let waiting = Task { try await mailbox.next() }
    await Task.yield()
    waiting.cancel()
    do {
      _ = try await waiting.value
      XCTFail("cancelled waiter succeeded")
    } catch is CancellationError {}
    mailbox.enqueue(
      .events([.init(event: event(), presentationEpoch: 3, subscriptionEpoch: 1)]))
    guard case .events(let values)? = try await mailbox.next() else {
      return XCTFail("wake stolen")
    }
    XCTAssertEqual(values.count, 1)
    mailbox.cancel()
  }
  func testIncompleteSectionCannotBecomeOperations() throws {
    var a = KirinoBroadcastEventView()
    a.has_source_offset = true
    a.has_completion_source_offset = true
    a.sequence = 1
    a.section_first_sequence = 1
    a.section_last_sequence = 2
    var b = a
    b.sequence = 2
    b.descriptor_ordinal = 1
    try [a, b].withUnsafeBufferPointer { try validateBroadcastSections($0) }
    XCTAssertThrowsError(try [a].withUnsafeBufferPointer { try validateBroadcastSections($0) })
    XCTAssertThrowsError(try [b].withUnsafeBufferPointer { try validateBroadcastSections($0) })
  }
  func testPresentationOrderCannotPassFutureEvent() throws {
    var timeline = BroadcastEventTimeline(
      observation: observation, presentationEpoch: 3, subscriptionEpoch: 1)
    try timeline.append([event(1), event(2, time: .immediate)])
    XCTAssertTrue(timeline.advance(clock(9)).isEmpty)
    XCTAssertEqual(timeline.advance(clock(10)).map(\.event.sequence), [1, 2])
  }

  func testScopeChangeDiscardsAlreadyQueuedOperations() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    let (_, token) = try control.current()
    let mailbox = BroadcastEventMailbox()
    try control.registerEvents(mailbox, token: token)
    mailbox.enqueue(
      .events([.init(event: event(), presentationEpoch: 3, subscriptionEpoch: 1)]))
    control.invalidatePresentation()
    guard case .gap? = try await mailbox.next() else {
      return XCTFail("queued old operation crossed source change")
    }
    mailbox.cancel()
  }
  func testWaiterLimitRecoversAfterCancellation() async throws {
    let mailbox = BroadcastEventMailbox()
    let waiting = (0..<8).map { _ in Task { try await mailbox.next() } }
    try await Task.sleep(for: .milliseconds(20))
    do {
      _ = try await mailbox.next()
      XCTFail("ninth waiter admitted")
    } catch { XCTAssertEqual(error as? BroadcastAccessError, .limited) }
    for waiter in waiting { waiter.cancel() }
    for waiter in waiting { _ = try? await waiter.value }
    mailbox.enqueue(
      .events([.init(event: event(), presentationEpoch: 3, subscriptionEpoch: 1)]))
    guard case .events? = try await mailbox.next() else {
      return XCTFail("wait quota not reclaimed")
    }
    mailbox.cancel()
  }

  func testIdleSubscriptionReadsClockSparingly() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    try fixture.configure(.init(information: [.catalog, .events]), control: control)
    try fixture.headers()
    let box = ClockBox(try await nativeClock(fixture, control: control))
    let coordinator = BroadcastEventCoordinator()
    let subscription = try await coordinator.subscribe(
      control, epoch: 3, clock: { box.current() })
    try await Task.sleep(for: .milliseconds(500))
    let reads = box.readCount
    await subscription.cancel()
    control.disable()
    XCTAssertGreaterThan(reads, 0)
    XCTAssertLessThanOrEqual(reads, 10, "idle subscription polled the presentation clock")
  }

  func testAtomicBaselineDoesNotReplayHistoricalOperations() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    try fixture.configure(.init(information: [.catalog, .events]), control: control)
    try fixture.headers()
    func send(_ group: UInt16) throws {
      let descriptor: [UInt8] = [
        0x40, 12, UInt8(group >> 4), UInt8(truncatingIfNeeded: group << 4), 0, 0, 0, 0, 0,
        0, 7, 0, 9, 0xaa,
      ]
      fixture.packets.add(0x150, InformationFixture.section(0x3d, group, descriptor))
      try fixture.flush()
    }
    try send(0x123)
    let coordinator = BroadcastEventCoordinator()
    var summary = KirinoBroadcastSummary()
    XCTAssertEqual(kirino_broadcast_query(fixture.collector, &summary), KIRINO_OK)
    let observation = AcquisitionIdentity(summary.stamp.observation)
    let snapshot = try await BroadcastExecutor().snapshot(control)
    let currentService = try XCTUnwrap(
      snapshot.catalog?.services.first?.components.first?.service)
    let clock = BroadcastPresentationClock(
      observation: observation, presentationEpoch: 3,
      service: currentService,
      position: .init(value: 10, timescale: 1), sourceOffset: 0,
      recordingPosition: .invalid, stc90kHz: nil, utcLower: .invalid, utcUpper: .invalid,
      paused: false)
    let box = ClockBox(clock)
    let subscription = try await coordinator.subscribe(
      control, epoch: 3, clock: { box.current() })
    let baseline = try await subscription.resynchronize()
    XCTAssertEqual(baseline.cursor.nextSequence, 2)
    XCTAssertTrue(baseline.nptReferences.isEmpty)
    try send(0x124)
    let next = Task { () -> BroadcastEventDelivery? in
      var iterator = subscription.updates.makeAsyncIterator()
      return await iterator.next()
    }
    box.advanceOffset()
    let timeout = Task {
      try? await Task.sleep(for: .seconds(1))
      next.cancel()
    }
    let delivered = await next.value
    timeout.cancel()
    guard case .events(let values) = delivered else {
      return XCTFail("new complete observation was not delivered")
    }
    XCTAssertEqual(values.map(\.event.sequence), [2])
    XCTAssertEqual(values.first?.event.privateBytes, Data([0xaa]))
    await subscription.cancel()
  }

  func testMailboxLimitsEventCountAcrossBatches() async throws {
    let mailbox = BroadcastEventMailbox(capacity: 2, byteCapacity: 100000)
    let values = (1...2).map {
      PresentedBroadcastEvent(
        event: event(UInt64($0)), presentationEpoch: 3, subscriptionEpoch: 1)
    }
    mailbox.enqueue(.events(values))
    mailbox.enqueue(.events(values))
    guard case .gap? = try await mailbox.next() else {
      return XCTFail("batch count hid event overflow")
    }
    mailbox.cancel()
  }
  func testModeSpecificOriginsAndRelativeProgramTime() throws {
    var evidence = clock(10)
    var start = KirinoRecordingOriginView()
    start.precision = KIRINO_RECORDING_PRECISION_BOUNDED
    start.estimated_utc = KirinoTime(value: 2000, timescale: 1, epoch: 0, valid: true)
    evidence.recordingStart = RecordingStartInformation(start)
    evidence.programStartUTC = .init(value: 1000, timescale: 1)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        event(time: .recordingUTC(.init(value: 1010, timescale: 1))), clock: evidence,
        references: [:]), .due)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        event(time: .broadcastUTC(.init(value: 2010, timescale: 1))), clock: evidence,
        references: [:]), .pending)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        event(time: .relative(raw: 0x0_0001_0000)), clock: evidence, references: [:]), .due)
  }

  func testCancelledMailboxCannotAcknowledgeResynchronization() throws {
    let mailbox = BroadcastEventMailbox()
    mailbox.cancel()
    XCTAssertThrowsError(try mailbox.resynchronize())
  }

  func testPostDiscontinuityReferenceNeedsLaterProvenInterval() throws {
    let operation = event(time: .npt(900000))
    var ref = BroadcastNPTReference(
      contentID: 0, postDiscontinuity: true, stcReference90kHz: 900000, nptReference: 900000,
      scaleNumerator: 1, scaleDenominator: 1)
    ref.completionSourceOffset = 100
    let refs = [BroadcastNPTScope(operation): [UInt8(0): ref]]
    var evidence = clock(10)
    XCTAssertEqual(
      BroadcastEventProjector.due(operation, clock: evidence, references: refs), .pending)
    evidence.intervalFirstPCROffset = 101
    XCTAssertEqual(
      BroadcastEventProjector.due(operation, clock: evidence, references: refs), .due)
    let wrapped = event(time: .npt((1 << 33) - 100))
    let negative = BroadcastNPTReference(
      contentID: 0, postDiscontinuity: false, stcReference90kHz: 900000, nptReference: -100,
      scaleNumerator: 0, scaleDenominator: 1)
    XCTAssertEqual(
      BroadcastEventProjector.due(
        wrapped, clock: evidence, references: [BroadcastNPTScope(wrapped): [0: negative]]),
      .due)
  }

  func testSignedScaleDirectionUsesNumeratorAndDenominator() {
    for numerator: Int16 in [-1, 1] {
      for denominator: Int16 in [-1, 1] {
        let descending = (numerator < 0) != (denominator < 0)
        let operation = event(time: .npt(descending ? 810000 : 990000))
        let reference = BroadcastNPTReference(
          contentID: 0, postDiscontinuity: false, stcReference90kHz: 900000,
          nptReference: 900000, scaleNumerator: numerator,
          scaleDenominator: denominator)
        let references = [BroadcastNPTScope(operation): [UInt8(0): reference]]
        XCTAssertEqual(
          BroadcastEventProjector.due(
            operation, clock: clock(10), references: references),
          .pending, "scale \(numerator)/\(denominator) delivered early")
        XCTAssertEqual(
          BroadcastEventProjector.due(
            operation, clock: clock(11), references: references),
          .due, "scale \(numerator)/\(denominator) missed target")
        XCTAssertEqual(
          BroadcastEventProjector.due(
            operation, clock: clock(12), references: references),
          .due)
      }
    }
  }

  private func sendReference(_ fixture: BroadcastFixture, postDiscontinuity: Bool) throws {
    let descriptor: [UInt8] = [
      0x17, 18, postDiscontinuity ? 0x80 : 0, 0, 0, 13, 187, 160,
      0, 0, 0, 0, 0, 13, 187, 160, 0, 1, 0, 1,
    ]
    fixture.packets.add(0x150, InformationFixture.section(0x3d, 0x123, descriptor))
    try fixture.flush()
  }

  private func sendNPTOperation(_ fixture: BroadcastFixture) throws {
    let descriptor: [UInt8] = [
      0x40, 12, 0x12, 0x40, 2, 0, 0, 13, 187, 160, 7, 0, 9, 0xaa,
    ]
    fixture.packets.add(0x150, InformationFixture.section(0x3d, 0x124, descriptor))
    try fixture.flush()
  }

  private func nativeClock(_ fixture: BroadcastFixture, control: BroadcastControl) async throws
    -> BroadcastPresentationClock
  {
    var summary = KirinoBroadcastSummary()
    try broadcastStatus(kirino_broadcast_query(fixture.collector, &summary))
    let snapshot = try await BroadcastExecutor().snapshot(control)
    let service = try XCTUnwrap(snapshot.catalog?.services.first?.components.first?.service)
    return BroadcastPresentationClock(
      observation: AcquisitionIdentity(summary.stamp.observation), presentationEpoch: 3,
      service: service, position: .init(value: 10, timescale: 1), sourceOffset: 0,
      recordingPosition: .invalid, stc90kHz: 900000, utcLower: .invalid, utcUpper: .invalid,
      paused: false)
  }

  private func nextDelivery(_ subscription: BroadcastEventSubscription) async
    -> BroadcastEventDelivery?
  {
    let next = Task {
      var iterator = subscription.updates.makeAsyncIterator()
      return await iterator.next()
    }
    let timeout = Task {
      try? await Task.sleep(for: .milliseconds(300))
      next.cancel()
    }
    let value = await next.value
    timeout.cancel()
    return value
  }

  func testNativePostDiscontinuityReferenceFromBaselineAndJournal() async throws {
    for inBaseline in [true, false] {
      let fixture = try BroadcastFixture()
      let control = fixture.control()
      try fixture.configure(.init(information: [.catalog, .events]), control: control)
      try fixture.headers()
      if inBaseline { try sendReference(fixture, postDiscontinuity: true) }
      var evidence = try await nativeClock(fixture, control: control)
      let box = ClockBox(evidence)
      let coordinator = BroadcastEventCoordinator()
      let subscription = try await coordinator.subscribe(
        control, epoch: 3, clock: { box.current() })
      if inBaseline {
        let baseline = try await subscription.resynchronize()
        let observed = try XCTUnwrap(baseline.nptReferences.first)
        XCTAssertEqual(
          observed.npt?.completionSourceOffset, observed.completionSourceOffset)
      }
      try await Task.sleep(for: .milliseconds(30))
      if !inBaseline { try sendReference(fixture, postDiscontinuity: true) }
      try sendNPTOperation(fixture)
      evidence.sourceOffset = UInt64.max
      box.replace(evidence)
      let receipt = DeliveryReceipt()
      let next = Task {
        let value = await self.nextDelivery(subscription)
        receipt.complete()
        return value
      }
      try await Task.sleep(for: .milliseconds(50))
      XCTAssertFalse(
        receipt.isComplete, "post-discontinuity reference used before a later PCR interval")
      evidence.intervalFirstPCROffset = UInt64.max
      box.replace(evidence)
      guard case .events(let values) = await next.value else {
        await subscription.cancel()
        control.disable()
        XCTFail("later PCR interval did not release NPT operation, baseline=\(inBaseline)")
        continue
      }
      XCTAssertEqual(values.map(\.event.messageID), [9])
      await subscription.cancel()
      control.disable()
    }
  }

  private func consumeNPTOperation(_ subscription: BroadcastEventSubscription) async {
    guard case .events(let values) = await nextDelivery(subscription) else {
      return XCTFail("retained NPT reference did not schedule the operation")
    }
    XCTAssertEqual(values.map(\.event.messageID), [9])
  }

  func testNativeJournalNPTReferenceRetainsAndReleasesCopyReservation() async throws {
    let fixture = try BroadcastFixture()
    let control = fixture.control()
    try fixture.configure(.init(information: [.catalog, .events]), control: control)
    try fixture.headers()
    var evidence = try await nativeClock(fixture, control: control)
    let box = ClockBox(evidence)
    let coordinator = BroadcastEventCoordinator()
    let subscription = try await coordinator.subscribe(
      control, epoch: 3, clock: { box.current() })
    try await Task.sleep(for: .milliseconds(30))
    var before = KirinoBroadcastWork()
    try broadcastStatus(kirino_broadcast_work(fixture.collector, &before))
    try sendReference(fixture, postDiscontinuity: false)
    evidence.sourceOffset = UInt64.max
    box.replace(evidence)
    try await Task.sleep(for: .milliseconds(100))
    try sendNPTOperation(fixture)
    await consumeNPTOperation(subscription)
    try await Task.sleep(for: .milliseconds(30))
    var held = KirinoBroadcastWork()
    try broadcastStatus(kirino_broadcast_work(fixture.collector, &held))
    XCTAssertGreaterThan(held.retention.copied_bytes, before.retention.copied_bytes)
    await subscription.cancel()
    var released = KirinoBroadcastWork()
    try broadcastStatus(kirino_broadcast_work(fixture.collector, &released))
    XCTAssertLessThan(released.retention.copied_bytes, held.retention.copied_bytes)
    control.disable()
  }

}
