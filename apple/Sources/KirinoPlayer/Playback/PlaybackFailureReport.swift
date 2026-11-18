// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

/// The evidence sent with a terminal failure. Every value is read when playback
/// fails, with any outgoing state retained from prior automatic live recoveries.
public struct PlaybackFailureReport: Sendable, Equatable {
  public let failure: PlaybackFailure
  public let diagnostic: PlaybackDiagnostic
  /// Each bounded resource with its limit, in a fixed order.
  public let budgets: [PlaybackBudgetUsage]
  /// The diagnostics before the failure, oldest first, ending with the failure's own.
  public let recent: [PlaybackDiagnosticRecord]
  /// The worker's step state when the failure came from a worker step.
  public let worker: PlaybackWorkerFailureState?
  public internal(set) var recoveries: [PlaybackRecoveryState] = []
}

public struct PlaybackDiagnosticRecord: Sendable, Equatable {
  /// Monotonic nanoseconds, comparable only within one process.
  public let firstAt: UInt64
  public fileprivate(set) var lastAt: UInt64
  /// The playback position when the diagnostic first occurred, when one was known.
  public let position: PlaybackTime?
  /// The first occurrence; later equal ones are counted in `repeats`.
  public let diagnostic: PlaybackDiagnostic
  /// How many equal diagnostics followed the first without another in between.
  public fileprivate(set) var repeats: UInt32
}

/// The newest diagnostics of a session. A burst of equal diagnostics occupies one
/// entry so that it does not evict earlier, different evidence.
struct PlaybackDiagnosticLog {
  static let capacity = 16
  private var entries: [PlaybackDiagnosticRecord] = []
  /// The oldest entry once `entries` is full.
  private var start = 0

  init() { entries.reserveCapacity(Self.capacity) }

  mutating func record(_ diagnostic: PlaybackDiagnostic, at now: UInt64, position: PlaybackTime?) {
    let newest = entries.isEmpty ? nil : (start + entries.count - 1) % entries.count
    if let newest, entries[newest].diagnostic.origin == diagnostic.origin,
      entries[newest].diagnostic.code == diagnostic.code,
      entries[newest].diagnostic.cause == diagnostic.cause,
      entries[newest].diagnostic.context == diagnostic.context
    {
      entries[newest].lastAt = now
      if entries[newest].repeats < .max { entries[newest].repeats += 1 }
      return
    }
    let record = PlaybackDiagnosticRecord(
      firstAt: now, lastAt: now, position: position,
      diagnostic: diagnostic, repeats: 0)
    if entries.count < Self.capacity {
      entries.append(record)
    } else {
      entries[start] = record
      start = (start + 1) % Self.capacity
    }
  }

  var ordered: [PlaybackDiagnosticRecord] { Array(entries[start...] + entries[..<start]) }
}

public struct PlaybackBudgetUsage: Sendable, Equatable {
  public enum Budget: Sendable, Hashable {
    /// Media handed from the worker and not yet presented.
    case stagedBytes(PlaybackTrack.Kind)
    case stagedCount(PlaybackTrack.Kind)
    /// Presented output kept for redisplay and handover.
    case retainedBytes(PlaybackTrack.Kind)
    case retainedFrames(PlaybackTrack.Kind)
    /// Compressed packets queued in the native worker.
    case packetBytes(PlaybackTrack.Kind)
    case packetCount(PlaybackTrack.Kind)
    /// Native video storage shared by decoding, conversion and retained output.
    case sharedVideoBytes, sharedVideoImages
    /// The current search for audio, bounded by the recovery limits.
    case audioSearchBytes, audioSearchMilliseconds
  }
  public let budget: Budget
  public let used: UInt64
  public let limit: UInt64
  /// The highest use this playback observed, where it is tracked.
  public let peak: UInt64?
  init(_ budget: Budget, used: Int, limit: Int, peak: Int? = nil) {
    self.init(
      budget, used: UInt64(max(used, 0)), limit: UInt64(max(limit, 0)),
      peak: peak.map { UInt64(max($0, 0)) })
  }
  init(_ budget: Budget, used: UInt64, limit: UInt64, peak: UInt64? = nil) {
    self.budget = budget
    self.used = used
    self.limit = limit
    self.peak = peak
  }
}

/// Native worker state copied from the step that failed.
public struct PlaybackWorkerFailureState: Sendable, Equatable, Codable {
  public struct PacketQueue: Sendable, Equatable, Codable {
    public let bytes, peakBytes, count, peakCount: Int
  }
  public let inputBytes: UInt64
  public let producedAudioBuffers, producedVideoFrames, discardedVideoOffers: UInt64
  public let invalidData, videoOverflows, videoRecoveryLimits: UInt64
  public let audioPackets, videoPackets: PacketQueue
  public let pendingVideoInput: Bool
  public let deinterlaceIntervals: Int
  init(_ view: KirinoAppleStepView) {
    inputBytes = view.input_bytes
    producedAudioBuffers = view.produced_audio_buffers
    producedVideoFrames = view.produced_video_frames
    discardedVideoOffers = view.discarded_video_offers
    invalidData = view.invalid_data
    videoOverflows = view.video_overflows
    videoRecoveryLimits = view.video_recovery_limits
    audioPackets = PacketQueue(
      bytes: view.audio_packet_bytes, peakBytes: view.peak_audio_packet_bytes,
      count: view.audio_packet_count, peakCount: view.peak_audio_packet_count)
    videoPackets = PacketQueue(
      bytes: view.video_packet_bytes, peakBytes: view.peak_video_packet_bytes,
      count: view.video_packet_count, peakCount: view.peak_video_packet_count)
    pendingVideoInput = view.pending_video_input
    deinterlaceIntervals = view.kd_intervals
  }
}
