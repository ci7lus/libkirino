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
  func end() { lock.withLock { ended = true } }
  func cancel(_ error: MMTApplicationDataError? = nil) {
    lock.withLock {
      cancelled = true
      self.error = error
    }
  }
}

final class MMTApplicationPresentationMailbox: @unchecked Sendable {
  private let lock = NSLock()
  private let capacity: Int
  private var queue: [MMTApplicationPresentationDelivery] = []
  private var waiter: (UUID, CheckedContinuation<MMTApplicationPresentationDelivery?, Error>)?
  private var closed = false
  private var error: MMTApplicationDataError?
  init(capacity: Int) { self.capacity = capacity }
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
    if queue.count >= capacity {
      queue = [.gap(.queueOverflow), .baseline(baseline)]
    } else {
      queue.append(delivery)
    }
    lock.unlock()
  }
  func reset(_ reason: MMTApplicationPresentationGap, baseline: MMTApplicationPresentationState) {
    lock.lock()
    guard !closed else {
      lock.unlock()
      return
    }
    queue = [.gap(reason), .baseline(baseline)]
    let waiting = waiter
    waiter = nil
    let first = waiting == nil ? nil : queue.removeFirst()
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
    if !drain { queue.removeAll() }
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
