// SPDX-License-Identifier: MPL-2.0
import Foundation

final class MMTApplicationPresentationLifetime: @unchecked Sendable {
  private let lock = NSLock()
  private var cancelled = false, ended = false
  private var error: MMTApplicationDataError?
  private var epoch: UInt64 = 1
  var canRead: Bool { lock.withLock { !cancelled } }
  var atEnd: Bool { lock.withLock { ended } }
  var failure: MMTApplicationDataError? { lock.withLock { error } }
  func matches(_ epoch: UInt64) -> Bool { lock.withLock { !cancelled && self.epoch == epoch } }
  func begin(_ epoch: UInt64) {
    lock.withLock {
      self.epoch = epoch
      ended = false
    }
  }
  var presentationEpoch: UInt64 { lock.withLock { epoch } }
  func end(ifEpoch expected: UInt64) -> Bool {
    lock.withLock {
      guard !cancelled, epoch == expected else { return false }
      ended = true
      return true
    }
  }
  func cancel(_ error: MMTApplicationDataError? = nil) {
    lock.withLock {
      cancelled = true
      self.error = error
    }
  }
}

final class MMTApplicationPresentationMailbox: @unchecked Sendable {
  private let lock = NSLock()
  private let capacity, byteCapacity: Int
  private var bytes = 0
  private var queue: [MMTApplicationPresentationDelivery] = []
  private var waiter: (UUID, CheckedContinuation<MMTApplicationPresentationDelivery?, Error>)?
  private var closed = false
  private var error: MMTApplicationDataError?
  init(capacity: Int, byteCapacity: Int = 8 * 1024 * 1024) {
    self.capacity = capacity
    self.byteCapacity = byteCapacity
  }
  private func resetQueue(
    _ reason: MMTApplicationPresentationGap, baseline: MMTApplicationPresentationState
  ) {
    let state =
      baseline.retainedByteCost + 64 <= byteCapacity
      ? baseline : .unavailable(epoch: baseline.presentationEpoch, state: .unknown, reason: .limit)
    queue = [.gap(reason), .baseline(state)]
    bytes = queue.reduce(0) { $0 + $1.retainedByteCost }
  }
  func enqueue(
    _ delivery: MMTApplicationPresentationDelivery, baseline: MMTApplicationPresentationState
  ) {
    lock.lock()
    guard !closed else {
      lock.unlock()
      return
    }
    if let waiting = waiter {
      waiter = nil
      lock.unlock()
      waiting.1.resume(returning: delivery)
      return
    }
    var delivery = delivery
    if case .resourcesChanged(let next) = delivery,
      case .resourcesChanged(let previous) = queue.last
    {
      var combined = previous
      for change in next {
        if let index = combined.firstIndex(where: { $0.scope == change.scope }) {
          combined[index] = change
        } else {
          combined.append(change)
        }
      }
      delivery = .resourcesChanged(combined)
      bytes -= queue.removeLast().retainedByteCost
    }
    let cost = delivery.retainedByteCost
    if queue.count >= capacity || cost > byteCapacity || bytes > byteCapacity - cost {
      resetQueue(.queueOverflow, baseline: baseline)
    } else {
      queue.append(delivery)
      bytes += cost
    }
    lock.unlock()
  }
  func reset(_ reason: MMTApplicationPresentationGap, baseline: MMTApplicationPresentationState) {
    lock.lock()
    guard !closed else {
      lock.unlock()
      return
    }
    resetQueue(reason, baseline: baseline)
    let waiting = waiter
    waiter = nil
    let first = waiting == nil ? nil : queue.removeFirst()
    if let first { bytes -= first.retainedByteCost }
    lock.unlock()
    if let waiting { waiting.1.resume(returning: first) }
  }
  func next() async throws -> MMTApplicationPresentationDelivery? {
    let id = UUID()
    return try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { continuation in
        lock.lock()
        if Task.isCancelled {
          lock.unlock()
          continuation.resume(throwing: CancellationError())
        } else if !queue.isEmpty {
          let value = queue.removeFirst()
          bytes -= value.retainedByteCost
          lock.unlock()
          continuation.resume(returning: value)
        } else if closed {
          let error = error
          lock.unlock()
          if let error {
            continuation.resume(throwing: error)
          } else {
            continuation.resume(returning: nil)
          }
        } else if waiter != nil {
          lock.unlock()
          continuation.resume(throwing: MMTApplicationDataError.limited)
        } else {
          waiter = (id, continuation)
          lock.unlock()
        }
      }
    } onCancel: {
      self.cancelWaiter(id)
    }
  }
  private func cancelWaiter(_ id: UUID) {
    lock.lock()
    guard waiter?.0 == id, let waiting = waiter else {
      lock.unlock()
      return
    }
    waiter = nil
    lock.unlock()
    waiting.1.resume(throwing: CancellationError())
  }
  func close(_ error: MMTApplicationDataError? = nil, drain: Bool = false) {
    lock.lock()
    closed = true
    self.error = error
    if !drain {
      queue.removeAll()
      bytes = 0
    }
    let waiting = waiter
    waiter = nil
    lock.unlock()
    if let error { waiting?.1.resume(throwing: error) } else { waiting?.1.resume(returning: nil) }
  }
}
final class MMTApplicationPresentationIteratorLease: Sendable {
  let mailbox: MMTApplicationPresentationMailbox
  private let release: @Sendable () -> Void
  init(_ mailbox: MMTApplicationPresentationMailbox, release: @escaping @Sendable () -> Void) {
    self.mailbox = mailbox
    self.release = release
  }
  deinit {
    mailbox.close()
    release()
  }
}

// Conservative accounting counts shared arrays for every queued delivery.
// A gap plus a minimal limited baseline is always permitted to report exhaustion.
extension MMTApplicationPresentationState {
  fileprivate var retainedByteCost: Int {
    var bytes = 512 + directories.reduce(0) { $0 + 128 + $1.baseDirectory.utf8.count }
    for app in ait?.applications ?? [] {
      bytes += 512
      if case .declared(let fields) = app.descriptor { bytes += fields.profiles.count * 32 }
      if case .declared(let rules) = app.permissions {
        bytes += rules.reduce(0) { $0 + 64 + $1.managedURLs.reduce(0) { $0 + 64 + $1.utf8.count } }
      }
      switch app.entry {
      case .http(let url): bytes += 64 + url.utf8.count
      case .broadcast(let base, let path): bytes += 128 + base.utf8.count + path.utf8.count
      case nil: break
      }
    }
    bytes += layout?.devices.reduce(0) { $0 + 128 + $1.regions.count * 32 } ?? 0
    return bytes
  }
}
extension MMTApplicationPresentationDelivery {
  fileprivate var retainedByteCost: Int {
    switch self {
    case .baseline(let state): state.retainedByteCost
    case .changes(let changes): 64 + changes.reduce(0) { $0 + 64 + $1.state.retainedByteCost }
    case .event(let event): 512 + event.privateData.count
    case .resourcesChanged(let changes): 64 + changes.count * 256
    case .viewerParticipation, .unsupported: 512
    case .gap: 64
    }
  }
}
