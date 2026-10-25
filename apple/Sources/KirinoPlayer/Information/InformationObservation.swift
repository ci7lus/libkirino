// SPDX-License-Identifier: MPL-2.0
import Foundation

public struct InformationObservation: AsyncSequence, Sendable {
  public typealias Element = InformationDelivery
  private let token: ObservationToken
  init(
    next: @escaping @Sendable () async throws -> InformationDelivery?,
    cancel: @escaping @Sendable () async -> Void
  ) {
    token = ObservationToken(next: next, cancel: cancel)
  }
  public func makeAsyncIterator() -> Iterator { Iterator(token: token, valid: token.claim()) }
  public func cancel() async { await token.cancel() }
  public struct Iterator: AsyncIteratorProtocol, Sendable {
    fileprivate let token: ObservationToken
    fileprivate let valid: Bool
    public mutating func next() async throws -> InformationDelivery? {
      guard valid else { throw InformationObservationFailure.concurrentIteration }
      return try await token.next()
    }
  }
}

private final class ObservationToken: @unchecked Sendable {
  private let lock = NSLock()
  private var claimed = false
  private var running = false
  private var cancelled = false
  private var cancellation: Task<Void, Never>?
  private let onNext: @Sendable () async throws -> InformationDelivery?
  private let onCancel: @Sendable () async -> Void
  init(
    next: @escaping @Sendable () async throws -> InformationDelivery?,
    cancel: @escaping @Sendable () async -> Void
  ) {
    onNext = next
    onCancel = cancel
  }
  deinit {
    if !cancelled {
      let cancel = onCancel
      Task { await cancel() }
    }
  }
  func claim() -> Bool {
    lock.withLock {
      guard !claimed else { return false }
      claimed = true
      return true
    }
  }
  func cancel() async {
    let task = lock.withLock {
      if let cancellation { return cancellation }
      cancelled = true
      let action = onCancel
      let task = Task { await action() }
      cancellation = task
      return task
    }
    await task.value
  }
  func next() async throws -> InformationDelivery? {
    let begin = try lock.withLock {
      guard !cancelled else { return false }
      guard !running else { throw InformationObservationFailure.concurrentIteration }
      running = true
      return true
    }
    guard begin else { return nil }
    defer { lock.withLock { running = false } }
    return try await withTaskCancellationHandler {
      if Task.isCancelled {
        await cancel()
        return nil
      }
      return try await onNext()
    } onCancel: {
      Task { await self.cancel() }
    }
  }
}
