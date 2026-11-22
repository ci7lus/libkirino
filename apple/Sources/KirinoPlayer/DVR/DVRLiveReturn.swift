// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

public enum DVRReturnMode: Sendable, Equatable {
  case immediate
  case catchUp(rate: Double)
  case preserveDelay
  func validatedRate() throws -> Double {
    if case .catchUp(let rate) = self {
      guard rate.isFinite, rate > 1, rate <= 2 else {
        throw DVRFailure.precondition(
          .invalidConfiguration, operation: .returnToLive, stage: .configuration)
      }
      return rate
    }
    return 1
  }
}
public struct DVRReturnResult: Sendable {
  public enum Reason: Sendable { case alreadyLive, jumped, caughtUp, delayPreserved }
  public let mode: DVRReturnMode
  public let requested, actual: DVRPosition?
  public let reason: Reason
}
public struct DVRReturnProgress: Sendable {
  public enum Phase: Sendable { case starting, catchingUp, completed, cancelled, failed }
  public let operationID: UUID
  public let mode: DVRReturnMode
  public let phase: Phase
  public let requested, current, edge: DVRPosition?
  public let sourceGap: PlaybackTime?
  public let effectiveRate: Double
  public let failure: DVRFailure?
}
enum DVRPlaybackMode {
  case history
  case catchingUp(UUID, Double)
  case followingLive, delayedLive
}
final class DVRReturnCommitGate: @unchecked Sendable {
  private enum State { case pending, cancelled, committed }
  private let lock = NSLock()
  private var state = State.pending
  func invalidate() {
    lock.withLock { if case .pending = state { state = .cancelled } }
  }
  func commit(_ body: () throws -> Void) throws {
    try lock.withLock {
      guard case .pending = state else {
        throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive)
      }
      try body()
      state = .committed
    }
  }
}
enum DVRReturnPolicy {
  static func tolerance(videoDuration: CMTime?) -> Int64 {
    guard let duration = videoDuration, duration.isNumeric, duration.seconds > 0 else {
      return 22500
    }
    return Int64((duration.seconds * 4 * 90000).rounded().clamped(to: 9000...45000))
  }
}
extension Double {
  fileprivate func clamped(to range: ClosedRange<Double>) -> Double {
    min(range.upperBound, max(range.lowerBound, self))
  }
}
final class DVRReturnUpdates: @unchecked Sendable {
  private let lock = NSLock()
  private var subscribers: [UUID: AsyncStream<DVRReturnProgress>.Continuation] = [:]
  private var latest: DVRReturnProgress?
  func stream() -> AsyncStream<DVRReturnProgress> {
    let pair = AsyncStream.makeStream(
      of: DVRReturnProgress.self, bufferingPolicy: .bufferingNewest(1))
    let id = UUID()
    let admitted = lock.withLock {
      guard subscribers.count < 8 else { return false }
      subscribers[id] = pair.continuation
      // The new stream has no consumer yet, so replay cannot resume a task.
      if let latest { pair.continuation.yield(latest) }
      return true
    }
    pair.continuation.onTermination = { [weak self] _ in self?.remove(id) }
    if !admitted { pair.continuation.finish() }
    return pair.stream
  }
  private func remove(_ id: UUID) { lock.withLock { _ = subscribers.removeValue(forKey: id) } }
  func publish(_ value: DVRReturnProgress) {
    let continuations = lock.withLock {
      latest = value
      return Array(subscribers.values)
    }
    for continuation in continuations { continuation.yield(value) }
  }
  deinit { for continuation in subscribers.values { continuation.finish() } }
}
