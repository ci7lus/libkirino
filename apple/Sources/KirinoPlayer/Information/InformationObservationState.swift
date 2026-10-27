// SPDX-License-Identifier: MPL-2.0
import Foundation

struct InformationObservationState: Sendable {
  private final class Cell: Sendable {
    let value: InformationValue
    init(_ value: InformationValue) { self.value = value }
  }
  private struct Slot: Sendable {
    let interests: Set<InformationInterest>
    var deliveredScope: InformationScope?
    var delivered: [InformationInterest: Cell] = [:]
    var waiter: CheckedContinuation<InformationDelivery?, Error>?
  }
  private(set) var scope: InformationScope?
  private var current: [InformationInterest: Cell] = [:]
  private var slots: [UUID: Slot] = [:]
  private(set) var deliveries: UInt64 = 0
  private(set) var committedValues: UInt64 = 0
  private(set) var suppressedValues: UInt64 = 0
  var count: Int { slots.count }
  var interests: Set<InformationInterest> {
    slots.values.reduce(into: []) { $0.formUnion($1.interests) }
  }
  var retainedDomainCount: Int { current.count }
  func contains(_ id: UUID) -> Bool { slots[id] != nil }
  mutating func register(interests: Set<InformationInterest>, scope: InformationScope) throws
    -> UUID
  {
    guard !interests.isEmpty else { throw InformationObservationFailure.emptyInterests }
    guard slots.count < 8 else { throw InformationObservationFailure.subscriberLimit }
    if self.scope != scope { reset(scope) }
    let id = UUID()
    slots[id] = Slot(interests: interests)
    return id
  }
  private mutating func reset(_ scope: InformationScope) {
    self.scope = scope
    current.removeAll(keepingCapacity: true)
    for id in Array(slots.keys) {
      slots[id]?.deliveredScope = nil
      slots[id]?.delivered.removeAll(keepingCapacity: true)
    }
  }
  mutating func commit(scope: InformationScope, values: [InformationValue]) {
    if self.scope != scope { reset(scope) }
    let wanted = interests
    for value in values where wanted.contains(value.interest) {
      if let old = current[value.interest], SemanticInformation.equal(old.value, value) {
        suppressedValues &+= 1
        continue
      }
      current[value.interest] = Cell(value)
      committedValues &+= 1
    }
    for id in Array(slots.keys) {
      guard let waiter = slots[id]?.waiter else { continue }
      slots[id]?.waiter = nil
      do {
        if let delivery = try take(id: id) {
          waiter.resume(returning: delivery)
        } else {
          slots[id]?.waiter = waiter
        }
      } catch {
        waiter.resume(throwing: error)
        cancel(id: id)
      }
    }
  }
  mutating func take(id: UUID) throws -> InformationDelivery? {
    guard var slot = slots[id], let scope else { return nil }
    guard slot.waiter == nil else { throw InformationObservationFailure.concurrentIteration }
    guard slot.interests.allSatisfy({ current[$0] != nil }) else { return nil }
    let baseline = slot.deliveredScope != scope
    var values: [InformationValue] = []
    for interest in slot.interests.sorted(by: { $0.order < $1.order }) {
      let cell = current[interest]!
      let previous = slot.delivered[interest]
      if baseline || previous == nil
        || (previous !== cell && !SemanticInformation.equal(previous!.value, cell.value))
      {
        values.append(cell.value)
      }
      slot.delivered[interest] = cell
    }
    slot.deliveredScope = scope
    slots[id] = slot
    if baseline {
      deliveries &+= 1
      return .baseline(.init(scope: scope, values: values))
    }
    guard !values.isEmpty else { return nil }
    deliveries &+= 1
    return .changes(.init(scope: scope, values: values))
  }
  mutating func park(id: UUID, waiter: CheckedContinuation<InformationDelivery?, Error>) throws {
    guard slots[id] != nil else {
      waiter.resume(returning: nil)
      return
    }
    if let ready = try take(id: id) {
      waiter.resume(returning: ready)
      return
    }
    slots[id]?.waiter = waiter
  }
  mutating func cancel(id: UUID) {
    let slot = slots.removeValue(forKey: id)
    let wanted = interests
    current = current.filter { wanted.contains($0.key) }
    slot?.waiter?.resume(returning: nil)
  }
  mutating func cancelAll() {
    let old = slots.values.compactMap(\.waiter)
    slots.removeAll()
    current.removeAll()
    for waiter in old { waiter.resume(returning: nil) }
  }
}

extension InformationInterest {
  fileprivate var order: Int {
    switch self {
    case .input: 0
    case .tracks: 1
    case .services: 2
    case .presentedProgram: 3
    case .caption(.normal): 4
    case .caption(.pictureInPicture): 5
    case .progress: 6
    case .acquisitionDetails: 7
    case .captionContent: 8
    }
  }
}
