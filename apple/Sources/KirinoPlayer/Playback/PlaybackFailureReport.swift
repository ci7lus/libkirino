// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

/// The evidence sent with a terminal failure. Every value is read when playback
/// fails; nothing is sampled before it.
public struct PlaybackFailureReport: Sendable, Equatable {
  public let diagnostic: PlaybackDiagnostic
  /// Each bounded resource with its limit, in a fixed order.
  public let budgets: [PlaybackBudgetUsage]
  /// The worker's step state when the failure came from a worker step.
  public let worker: PlaybackWorkerFailureState?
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
public struct PlaybackWorkerFailureState: Sendable, Equatable {
  public struct PacketQueue: Sendable, Equatable {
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
