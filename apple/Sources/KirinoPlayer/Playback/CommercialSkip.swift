// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge

public struct CommercialSkipConfiguration: Sendable, Equatable {
  /// Emits suspected break starts at the playback clock. Playback continues normally.
  public var notifyBreakStarts: Bool
  public var searchEffort: CommercialSkipSearchEffort
  /// The longer probe window, in seconds of media. 1.5...4.0.
  public var probeWindowSeconds: Double
  public init(
    searchEffort: CommercialSkipSearchEffort = .automatic, probeWindowSeconds: Double = 2.0,
    notifyBreakStarts: Bool = false
  ) {
    self.notifyBreakStarts = notifyBreakStarts
    self.searchEffort = searchEffort
    self.probeWindowSeconds = probeWindowSeconds
  }
  func validated() throws -> CommercialSkipConfiguration {
    guard (1.5...4.0).contains(probeWindowSeconds) else { throw PlaybackFailure.invalidValue }
    return self
  }
}
public enum CommercialSkipSearchEffort: Sendable, Equatable { case automatic, economical, thorough }
public struct CommercialSkipResult: Sendable, Equatable {
  public enum Reason: Sendable, Equatable {
    case gridEnded, budgetExhausted, readFailed, sourceEnded
  }
  public enum Outcome: Sendable, Equatable {
    case skipped(reason: Reason)
    case noBreakFound, passed, sourceChanged, cancelled
  }
  public let outcome: Outcome
  /// Where the viewer first requested a skip in this break, in media time.
  public let origin: PlaybackTime
  /// The media time landed at. nil unless the skip landed.
  public let target: PlaybackTime?
  /// Whether this skip stored a physical byte position for undo.
  public let canUndo: Bool
}
public struct CommercialBreakSuspected: Sendable, Equatable {
  /// Start of the silence, in media time.
  public let start: PlaybackTime
  /// Earliest media time at which the rule can decide.
  public let decision: PlaybackTime
}
public enum CommercialSkipEvent: Sendable, Equatable {
  case started(automatic: Bool)
  case finished(CommercialSkipResult)
  case breakSuspected(CommercialBreakSuspected)
}

enum CommercialSkipTrigger: Sendable, Equatable { case manual, automatic }

struct CommercialSkipOrigin: Sendable, Equatable {
  let time: PlaybackTime
  let byteOffset: UInt64?
}
struct CommercialSkipUndo: Sendable {
  let origin: CommercialSkipOrigin
  let end: PlaybackTime
}

/// One value for the whole of a skip, owned by the session.
enum CommercialSkipPhase: Sendable, Equatable {
  case idle
  /// No recent silence to start from; the walk starts at the next one.
  case waiting(origin: CommercialSkipOrigin, trigger: CommercialSkipTrigger, deadline: PlaybackTime)
  case walking(origin: CommercialSkipOrigin, trigger: CommercialSkipTrigger)
  case seeking(origin: CommercialSkipOrigin, target: PlaybackTime)
  var origin: CommercialSkipOrigin? {
    switch self {
    case .idle: nil
    case .waiting(let origin, _, _), .walking(let origin, _), .seeking(let origin, _): origin
    }
  }
}
extension CommercialSkipWalk {
  /// A press outside a break finds no end, so older silences would only add requests.
  static func anchors(_ anchors: [Int64], effort: KirinoCommercialSearchEffort) -> [Int64] {
    effort == KIRINO_COMMERCIAL_SEARCH_ECONOMICAL ? Array(anchors.prefix(2)) : anchors
  }
}

enum CommercialSkipLanding {
  /// A landing sits one second before the end the walk found, so the viewer sees the commercial finish.
  static let marginMicroseconds: Int64 = 1_000_000
  /// The time to land at, or nil when the walk gives no landing: no silence
  /// past the position, a changed source, or a cancelled walk.
  static func target(walk: KirinoCommercialWalkResult, position: PlaybackTime) -> PlaybackTime? {
    switch walk.reason {
    case KIRINO_WALK_GRID_ENDED, KIRINO_WALK_BUDGET_EXHAUSTED, KIRINO_WALK_READ_FAILED,
      KIRINO_WALK_SOURCE_ENDED:
      break
    default: return nil
    }
    guard walk.has_end, walk.end_us > microseconds(position) else { return nil }
    return PlaybackTime(value: walk.end_us - marginMicroseconds, timescale: 1_000_000, epoch: 0)
  }
  static func microseconds(_ time: PlaybackTime) -> Int64 {
    CMTimeConvertScale(time.cmTime, timescale: 1_000_000, method: .roundHalfAwayFromZero).value
  }
}
