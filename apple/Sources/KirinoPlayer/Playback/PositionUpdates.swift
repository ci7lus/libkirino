// SPDX-License-Identifier: MPL-2.0
import Foundation

final class PositionUpdates: @unchecked Sendable {
  private let lock = NSLock()
  private var subscribers: [UUID: AsyncStream<PlaybackPositionSnapshot>.Continuation] = [:]
  func stream(initial: PlaybackPositionSnapshot) throws -> AsyncStream<PlaybackPositionSnapshot> {
    try lock.withLock {
      guard subscribers.count < 8 else { throw PlaybackPositionSubscriptionError.subscriberLimit }
      let pair = AsyncStream.makeStream(
        of: PlaybackPositionSnapshot.self, bufferingPolicy: .bufferingNewest(1))
      let id = UUID()
      pair.continuation.onTermination = { [weak self] _ in self?.remove(id) }
      subscribers[id] = pair.continuation
      pair.continuation.yield(initial)
      return pair.stream
    }
  }
  private func remove(_ id: UUID) { lock.withLock { _ = subscribers.removeValue(forKey: id) } }
  func publish(_ value: PlaybackPositionSnapshot) {
    lock.withLock { for c in subscribers.values { c.yield(value) } }
  }
  deinit { for c in subscribers.values { c.finish() } }
}
