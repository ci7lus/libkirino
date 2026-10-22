// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge

public enum BroadcastEventTime: Sendable, Equatable {
  case immediate
  case recordingPosition(PlaybackTime)
  case recordingUTC(PlaybackTime)
  case broadcastUTC(PlaybackTime)
  case npt(UInt64)
  case relative(raw: UInt64)
  case unknown(mode: UInt8, raw: UInt64)
}
public struct BroadcastNPTReference: Sendable, Equatable {
  public let contentID: UInt8
  public let postDiscontinuity: Bool
  public let stcReference90kHz: UInt64
  public let nptReference: Int64
  public let scaleNumerator, scaleDenominator: Int16
  var completionSourceOffset: UInt64? = nil
  var storage: InformationStorage? = nil
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.contentID == rhs.contentID && lhs.postDiscontinuity == rhs.postDiscontinuity
      && lhs.stcReference90kHz == rhs.stcReference90kHz
      && lhs.nptReference == rhs.nptReference
      && lhs.scaleNumerator == rhs.scaleNumerator
      && lhs.scaleDenominator == rhs.scaleDenominator
  }
}
public struct ObservedBroadcastEvent: Sendable {
  public let observation: AcquisitionIdentity
  public let service: PlaybackServiceID
  public let componentTag: UInt8
  public let pid, groupID: UInt16
  public let dataEventID, version: UInt8
  public let descriptorOrdinal: UInt16
  public let sequence, sourceOffset, completionSourceOffset: UInt64
  public let time: BroadcastEventTime
  public let messageType: UInt8
  public let messageID: UInt16
  public let privateBytes: Data
  public let npt: BroadcastNPTReference?
  private var storage: InformationStorage? = nil
  init(
    observation: AcquisitionIdentity, service: PlaybackServiceID, componentTag: UInt8,
    pid: UInt16, groupID: UInt16, dataEventID: UInt8, version: UInt8, descriptorOrdinal: UInt16,
    sequence: UInt64, sourceOffset: UInt64, completionSourceOffset: UInt64,
    time: BroadcastEventTime, messageType: UInt8, messageID: UInt16, privateBytes: Data,
    npt: BroadcastNPTReference?, storage: InformationStorage? = nil
  ) {
    self.observation = observation
    self.service = service
    self.componentTag = componentTag
    self.pid = pid
    self.groupID = groupID
    self.dataEventID = dataEventID
    self.version = version
    self.descriptorOrdinal = descriptorOrdinal
    self.sequence = sequence
    self.sourceOffset = sourceOffset
    self.completionSourceOffset = completionSourceOffset
    self.time = time
    self.messageType = messageType
    self.messageID = messageID
    self.privateBytes = privateBytes
    self.npt = npt
    self.storage = storage
  }
}
public struct PresentedBroadcastEvent: Sendable {
  public let event: ObservedBroadcastEvent
  public let presentationEpoch, subscriptionEpoch: UInt64
}
public enum BroadcastEventDelivery: Sendable {
  case events([PresentedBroadcastEvent])
  case gap(BroadcastGap)
  var eventCount: Int {
    if case .events(let values) = self { return values.count }
    return 0
  }
  var byteCost: Int {
    switch self {
    case .events(let values):
      return 128 + values.reduce(0) { $0 + 384 + $1.event.privateBytes.count }
    case .gap: return 128
    }
  }
  var sequence: UInt64 {
    if case .events(let values) = self { return values.last?.event.sequence ?? 0 }
    return 0
  }
}
public struct BroadcastPresentationBaseline: Sendable {
  public let stamp: BroadcastStamp
  public let presentationEpoch, subscriptionEpoch: UInt64
  public let cursor: BroadcastCursor
  public let state: BroadcastModuleState
  public let nptReferences: [ObservedBroadcastEvent]
  public let catalog: BroadcastCatalog?
}
struct BroadcastPresentationClock: Sendable {
  let observation: AcquisitionIdentity
  var presentationEpoch: UInt64
  let service: PlaybackServiceID
  let position: PlaybackTime
  var sourceOffset: UInt64
  let recordingPosition: PlaybackTime
  let stc90kHz: UInt64?
  let utcLower, utcUpper: PlaybackTime
  let paused: Bool
  var recordingStartLower: PlaybackTime = .invalid
  var recordingStartUpper: PlaybackTime = .invalid
  var programStartUTC: PlaybackTime = .invalid
  var intervalFirstPCROffset: UInt64 = 0
}
struct BroadcastNPTScope: Hashable {
  let service: PlaybackServiceID
  let component: UInt8
  let pid: UInt16
  init(_ event: ObservedBroadcastEvent) {
    service = event.service
    component = event.componentTag
    pid = event.pid
  }
}
enum BroadcastEventProjector {
  enum NPTValue: Equatable {
    case value(Int64)
    case pending
    case unsupported
  }
  enum Eligibility: Equatable { case due, pending, unsupported }
  static func npt(_ ref: BroadcastNPTReference, stc90kHz: UInt64) -> NPTValue {
    guard !ref.postDiscontinuity else { return .pending }
    guard ref.scaleDenominator != 0 else { return .unsupported }
    let modulus: Int64 = 1 << 33
    var delta = Int64(stc90kHz & UInt64(modulus - 1)) - Int64(ref.stcReference90kHz)
    if delta > modulus / 2 { delta -= modulus }
    if delta < -modulus / 2 { delta += modulus }
    let scaled = delta * Int64(ref.scaleNumerator) / Int64(ref.scaleDenominator)
    let (value, overflow) = ref.nptReference.addingReportingOverflow(scaled)
    return overflow ? .unsupported : .value(value)
  }
  static func reached(_ target: PlaybackTime, _ current: PlaybackTime) -> Eligibility {
    guard target.valid, current.valid else { return .pending }
    return CMTimeCompare(current.cmTime, target.cmTime) >= 0 ? .due : .pending
  }
  static func due(
    _ event: ObservedBroadcastEvent, clock: BroadcastPresentationClock,
    references: [BroadcastNPTScope: [UInt8: BroadcastNPTReference]]
  ) -> Eligibility {
    guard !clock.paused, clock.position.valid, event.observation == clock.observation,
      event.service == clock.service, clock.sourceOffset >= event.completionSourceOffset
    else { return .pending }
    switch event.time {
    case .immediate: return .due
    case .recordingPosition(let target): return reached(target, clock.recordingPosition)
    case .recordingUTC(let target):
      guard clock.recordingStartUpper.valid, clock.recordingPosition.valid else {
        return .pending
      }
      let current = PlaybackTime(
        CMTimeAdd(clock.recordingStartLower.cmTime, clock.recordingPosition.cmTime),
        epoch: 0)
      return reached(target, current)
    case .broadcastUTC(let target): return reached(target, clock.utcLower)
    case .npt(let target):
      guard let stc = clock.stc90kHz, let values = references[BroadcastNPTScope(event)],
        values.count == 1, let observedReference = values.values.first
      else { return .pending }
      let ref: BroadcastNPTReference
      if observedReference.postDiscontinuity,
        let offset = observedReference.completionSourceOffset,
        clock.intervalFirstPCROffset > offset
      {
        ref = BroadcastNPTReference(
          contentID: observedReference.contentID, postDiscontinuity: false,
          stcReference90kHz: observedReference.stcReference90kHz,
          nptReference: observedReference.nptReference,
          scaleNumerator: observedReference.scaleNumerator,
          scaleDenominator: observedReference.scaleDenominator)
      } else {
        ref = observedReference
      }
      switch npt(ref, stc90kHz: stc) {
      case .value(let value):
        let modulus: Int64 = 1 << 33
        var delta = (value & (modulus - 1)) - Int64(target)
        if delta > modulus / 2 { delta -= modulus }
        if delta < -modulus / 2 { delta += modulus }
        let descending = Int32(ref.scaleNumerator) * Int32(ref.scaleDenominator) < 0
        return (descending ? delta <= 0 : delta >= 0) ? .due : .pending
      case .pending: return .pending
      case .unsupported: return .unsupported
      }
    case .relative(let raw):
      guard clock.programStartUTC.valid else { return .pending }
      func bcd(_ n: UInt64) -> Int64 { Int64((n >> 4 & 15) * 10 + (n & 15)) }
      let milliseconds =
        (bcd(raw >> 28) * 3600 + bcd(raw >> 20) * 60 + bcd(raw >> 12)) * 1000
        + Int64((raw >> 8 & 15) * 100 + (raw >> 4 & 15) * 10 + (raw & 15))
      let target = PlaybackTime(
        CMTimeAdd(
          clock.programStartUTC.cmTime, CMTime(value: milliseconds, timescale: 1000)),
        epoch: 0)
      return reached(target, clock.utcLower)
    case .unknown: return .pending
    }
  }
}
struct BroadcastEventTimeline {
  let observation: AcquisitionIdentity
  let presentationEpoch, subscriptionEpoch: UInt64
  private(set) var pending: [ObservedBroadcastEvent] = []
  private(set) var references: [BroadcastNPTScope: [UInt8: BroadcastNPTReference]] = [:]
  init(observation: AcquisitionIdentity, presentationEpoch: UInt64, subscriptionEpoch: UInt64) {
    self.observation = observation
    self.presentationEpoch = presentationEpoch
    self.subscriptionEpoch = subscriptionEpoch
  }
  private var initialOffset: UInt64?
  mutating func establishCut(_ clock: BroadcastPresentationClock) {
    guard initialOffset == nil else { return }
    initialOffset = clock.sourceOffset
  }
  mutating func append(_ values: [ObservedBroadcastEvent]) throws {
    guard values.allSatisfy({ $0.observation == observation }),
      zip(values, values.dropFirst()).allSatisfy({ $0.sequence < $1.sequence }),
      pending.count + values.count <= 256,
      pending.reduce(0, { $0 + 384 + $1.privateBytes.count })
        + values.reduce(0, { $0 + 384 + $1.privateBytes.count }) <= 256 * 1024
    else { throw BroadcastAccessError.limited }
    pending += values
  }
  mutating func advance(_ clock: BroadcastPresentationClock) -> [PresentedBroadcastEvent] {
    guard clock.presentationEpoch == presentationEpoch, clock.observation == observation,
      clock.position.valid, !clock.paused
    else { return [] }
    var delivered: [PresentedBroadcastEvent] = []
    var remaining: [ObservedBroadcastEvent] = []
    var blocked = false
    for event in pending {
      if let cut = initialOffset, event.completionSourceOffset < cut { continue }
      if event.service != clock.service || event.completionSourceOffset > clock.sourceOffset {
        remaining.append(event)
        blocked = true
        continue
      }
      if let npt = event.npt {
        references[BroadcastNPTScope(event), default: [:]][npt.contentID] = npt
        continue
      }
      if blocked {
        remaining.append(event)
        continue
      }
      switch BroadcastEventProjector.due(event, clock: clock, references: references) {
      case .due:
        delivered.append(
          .init(
            event: event, presentationEpoch: presentationEpoch,
            subscriptionEpoch: subscriptionEpoch))
      case .pending, .unsupported:
        remaining.append(event)
        blocked = true
      }
    }
    pending = remaining
    return delivered
  }
  mutating func baseline(_ references: [ObservedBroadcastEvent]) {
    pending.removeAll()
    self.references.removeAll()
    for event in references {
      if let npt = event.npt {
        self.references[BroadcastNPTScope(event), default: [:]][npt.contentID] = npt
      }
    }
    initialOffset = nil
  }
}

final class BroadcastEventMailbox: @unchecked Sendable {
  private let lock = NSLock()
  private let capacity, byteCapacity: Int
  private var queue: [BroadcastEventDelivery] = []
  private var bytes = 0
  private var events = 0
  private var gap: BroadcastGap?
  private var cancelled = false
  private var waiters: [(UUID, CheckedContinuation<BroadcastEventDelivery?, Error>)] = []
  init(capacity: Int = 256, byteCapacity: Int = 256 * 1024) {
    self.capacity = capacity
    self.byteCapacity = byteCapacity
  }
  var queuedUsage: (events: Int, bytes: Int) { lock.withLock { (events, bytes) } }
  var isCancelled: Bool { lock.withLock { cancelled } }
  var requiresResynchronization: Bool { lock.withLock { gap != nil } }
  func enqueue(_ delivery: BroadcastEventDelivery) {
    var waiting: CheckedContinuation<BroadcastEventDelivery?, Error>?
    var value = delivery
    lock.lock()
    guard !cancelled, gap == nil else {
      lock.unlock()
      return
    }
    if case .gap(let loss) = delivery {
      gap = loss
      queue.removeAll()
      bytes = 0
      events = 0
    }
    if delivery.eventCount > capacity - events || delivery.byteCost > byteCapacity - bytes {
      let first = queue.first?.sequence ?? delivery.sequence
      value = .gap(
        BroadcastGap(
          KirinoBroadcastGap(
            reasons: UInt32(KIRINO_BROADCAST_GAP_OVERFLOW), has_lost_range: true,
            first_lost_sequence: first, last_lost_sequence: delivery.sequence,
            first_available_sequence: delivery.sequence + 1,
            last_available_sequence: delivery.sequence)))
      if case .gap(let loss) = value { gap = loss }
      queue.removeAll()
      bytes = 0
      events = 0
    }
    if !waiters.isEmpty {
      waiting = waiters.removeFirst().1
    } else {
      queue.append(value)
      bytes += value.byteCost
      events += value.eventCount
    }
    lock.unlock()
    waiting?.resume(returning: value)
  }
  func next() async throws -> BroadcastEventDelivery? {
    let id = UUID()
    return try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { continuation in
        lock.lock()
        if Task.isCancelled {
          lock.unlock()
          continuation.resume(throwing: CancellationError())
        } else if cancelled {
          lock.unlock()
          continuation.resume(returning: nil)
        } else if !queue.isEmpty {
          let value = queue.removeFirst()
          bytes -= value.byteCost
          events -= value.eventCount
          lock.unlock()
          continuation.resume(returning: value)
        } else if waiters.count >= 8 {
          lock.unlock()
          continuation.resume(throwing: BroadcastAccessError.limited)
        } else {
          waiters.append((id, continuation))
          lock.unlock()
        }
      }
    } onCancel: {
      self.cancelWaiter(id)
    }
  }
  private func cancelWaiter(_ id: UUID) {
    lock.lock()
    guard let index = waiters.firstIndex(where: { $0.0 == id }) else {
      lock.unlock()
      return
    }
    let waiter = waiters.remove(at: index).1
    lock.unlock()
    waiter.resume(throwing: CancellationError())
  }
  func resynchronize() throws {
    try lock.withLock {
      guard !cancelled else { throw BroadcastAccessError.cancelled }
      gap = nil
      queue.removeAll()
      bytes = 0
      events = 0
    }
  }
  func cancel() {
    lock.lock()
    cancelled = true
    queue.removeAll()
    bytes = 0
    events = 0
    let pending = waiters
    waiters.removeAll()
    lock.unlock()
    for (_, waiter) in pending { waiter.resume(returning: nil) }
  }
}
public final class BroadcastEventSubscription: Sendable {
  public let updates: AsyncStream<BroadcastEventDelivery>
  private let mailbox: BroadcastEventMailbox
  private let resync: @Sendable () async throws -> BroadcastPresentationBaseline
  private let finish: @Sendable () async -> Void
  init(
    mailbox: BroadcastEventMailbox,
    resync: @escaping @Sendable () async throws -> BroadcastPresentationBaseline,
    finish: @escaping @Sendable () async -> Void
  ) {
    self.mailbox = mailbox
    self.resync = resync
    self.finish = finish
    updates = AsyncStream(
      unfolding: { try? await mailbox.next() }, onCancel: { mailbox.cancel() })
  }
  public func resynchronize() async throws -> BroadcastPresentationBaseline { try await resync() }
  public func cancel() async {
    mailbox.cancel()
    await finish()
  }
  deinit { mailbox.cancel() }
}
