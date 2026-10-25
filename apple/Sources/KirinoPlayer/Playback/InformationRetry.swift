// SPDX-License-Identifier: MPL-2.0
import Foundation

struct InformationRetryDeadline: Sendable {
  static let minimumDelay: Duration = .milliseconds(110)
  enum Action: Equatable {
    case waiting(Duration)
    case ready, cancelled
  }
  private var deadline: ContinuousClock.Instant?
  mutating func request(now: ContinuousClock.Instant) -> Bool {
    let first = deadline == nil
    deadline = now + Self.minimumDelay
    return first
  }
  mutating func take(now: ContinuousClock.Instant) -> Action {
    guard let deadline else { return .cancelled }
    if now < deadline { return .waiting(deadline - now) }
    self.deadline = nil
    return .ready
  }
  mutating func cancel() { deadline = nil }
}
