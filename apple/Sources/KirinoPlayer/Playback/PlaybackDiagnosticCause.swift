// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

/// What produced a diagnostic, when the reporting site knows it.
public enum PlaybackDiagnosticCause: Sendable, Equatable {
  /// A worker step refused because the named budget was exceeded.
  case budget(PlaybackBudgetExceeded)
  /// A bound was exceeded at a site that does not name it.
  case unnamedLimit
  /// A worker step discarded data it could not decode or demultiplex.
  case invalidData
  /// The worker dropped queued video because its packet budget overflowed.
  case videoOverflow
  /// Video exceeded its packet budget with no later run to recover into.
  case videoRecoveryLimit
  /// Audio was searched for up to the recovery bound and playback continued without it.
  case audioTemporarilyMissing(PlaybackAudioSearchBound, limit: UInt64, used: UInt64)
  /// A caption unit was rejected with this native status.
  case captionRejected(status: Int32)
  /// Video larger than 4K is decoded without hardware, so it may not keep up.
  case ultraHDSoftwareDecode(width: Int, height: Int)

  var reachedLimit: Bool {
    switch self {
    case .budget, .unnamedLimit, .videoOverflow, .videoRecoveryLimit, .audioTemporarilyMissing: true
    case .captionRejected(let status): status == Int32(KIRINO_LIMIT.rawValue)
    case .invalidData, .ultraHDSoftwareDecode: false
    }
  }
}

public enum PlaybackAudioSearchBound: Sendable, Equatable { case bytes, milliseconds }

/// Values are those known where the bound fired; `nil` means the site did not know it.
/// Units are bytes, except counts for `packetCount`, `queuedRuns` and `counter`, and
/// the bound's own unit for `codecRecovery`.
public struct PlaybackBudgetExceeded: Sendable, Equatable {
  public let budget: PlaybackBudget
  public let kind: PlaybackTrack.Kind?
  public let limit, used, requested: UInt64?
  public init(
    budget: PlaybackBudget, kind: PlaybackTrack.Kind? = nil,
    limit: UInt64? = nil, used: UInt64? = nil, requested: UInt64? = nil
  ) {
    self.budget = budget
    self.kind = kind
    self.limit = limit
    self.used = used
    self.requested = requested
  }
}

public enum PlaybackBudget: Sendable, Equatable {
  /// Compressed bytes or packets queued for one kind.
  case packetBytes, packetCount
  /// Runs waiting behind the active one.
  case queuedRuns
  /// One packet larger than the replay bound.
  case replayPacket
  /// Video over budget with no run to recover into.
  case recoveryTarget
  /// A decoded, converted or scaled frame larger than the media bound.
  case frameBytes
  /// The image bound of the shared video budget or the scaler.
  case imageBound
  /// The deinterlacer's pending bound.
  case deinterlace
  case codecRecovery(PlaybackCodecRecoveryBound)
  case input(PlaybackInputBound)
  /// A core demux limit whose cause is not exposed.
  case demux
  case decoder(PlaybackDecoderReason)
  case counter(PlaybackCounter)
}

public enum PlaybackCodecRecoveryBound: Sendable, Equatable {
  case unknown, calls, bytes, milliseconds
}
public enum PlaybackInputBound: Sendable, Equatable { case unknown, bytes, reads, deadline }
public enum PlaybackCounter: Sendable, Equatable {
  case unknown, videoSampleSerial, videoFrameSerial, inputBytes
}
public enum PlaybackDecoderReason: Sendable, Equatable {
  case unknown, codecUnavailable, profileUnsupported, hardwareUnavailable
  case pixelFormatUnsupported, resourceLimit, allocationFailed
}

extension PlaybackTrack.Kind {
  init?(native: KirinoMediaKind) {
    switch native {
    case KIRINO_MEDIA_AUDIO: self = .audio
    case KIRINO_MEDIA_VIDEO: self = .video
    case KIRINO_MEDIA_CAPTION: self = .caption
    default: return nil
    }
  }
}

extension PlaybackBudgetExceeded {
  init?(_ native: KirinoAppleLimitDetail) {
    let reason = native.reason
    let budget: PlaybackBudget
    switch native.budget {
    case KIRINO_APPLE_BUDGET_PACKET_BYTES: budget = .packetBytes
    case KIRINO_APPLE_BUDGET_PACKET_COUNT: budget = .packetCount
    case KIRINO_APPLE_BUDGET_QUEUED_RUNS: budget = .queuedRuns
    case KIRINO_APPLE_BUDGET_REPLAY_PACKET: budget = .replayPacket
    case KIRINO_APPLE_BUDGET_RECOVERY_TARGET: budget = .recoveryTarget
    case KIRINO_APPLE_BUDGET_FRAME_BYTES: budget = .frameBytes
    case KIRINO_APPLE_BUDGET_IMAGE_BOUND: budget = .imageBound
    case KIRINO_APPLE_BUDGET_DEINTERLACE: budget = .deinterlace
    case KIRINO_APPLE_BUDGET_DEMUX: budget = .demux
    case KIRINO_APPLE_BUDGET_CODEC_RECOVERY:
      budget = .codecRecovery(.init(native: KirinoAppleCodecRecoveryLimit(reason)))
    case KIRINO_APPLE_BUDGET_INPUT: budget = .input(.init(native: KirinoAppleInputLimit(reason)))
    case KIRINO_APPLE_BUDGET_DECODER: budget = .decoder(.init(native: KirinoDecodeReason(reason)))
    case KIRINO_APPLE_BUDGET_COUNTER: budget = .counter(.init(native: KirinoAppleCounter(reason)))
    default: return nil
    }
    self.init(
      budget: budget, kind: PlaybackTrack.Kind(native: native.kind),
      limit: native.limit_valid ? native.limit : nil,
      used: native.used_valid ? native.used : nil,
      requested: native.requested_valid ? native.requested : nil)
  }
}

extension PlaybackCodecRecoveryBound {
  init(native: KirinoAppleCodecRecoveryLimit) {
    self =
      switch native {
      case KIRINO_APPLE_CODEC_RECOVERY_CALLS: .calls
      case KIRINO_APPLE_CODEC_RECOVERY_BYTES: .bytes
      case KIRINO_APPLE_CODEC_RECOVERY_MILLISECONDS: .milliseconds
      default: .unknown
      }
  }
}
extension PlaybackInputBound {
  init(native: KirinoAppleInputLimit) {
    self =
      switch native {
      case KIRINO_APPLE_INPUT_LIMIT_BYTES: .bytes
      case KIRINO_APPLE_INPUT_LIMIT_READS: .reads
      case KIRINO_APPLE_INPUT_LIMIT_DEADLINE: .deadline
      default: .unknown
      }
  }
}
extension PlaybackDecoderReason {
  init(native: KirinoDecodeReason) {
    self =
      switch native {
      case KIRINO_DECODE_CODEC_UNAVAILABLE: .codecUnavailable
      case KIRINO_DECODE_PROFILE_UNSUPPORTED: .profileUnsupported
      case KIRINO_DECODE_HARDWARE_UNAVAILABLE: .hardwareUnavailable
      case KIRINO_DECODE_PIXEL_FORMAT_UNSUPPORTED: .pixelFormatUnsupported
      case KIRINO_DECODE_RESOURCE_LIMIT: .resourceLimit
      case KIRINO_DECODE_ALLOCATION_FAILED: .allocationFailed
      default: .unknown
      }
  }
}
extension PlaybackCounter {
  init(native: KirinoAppleCounter) {
    self =
      switch native {
      case KIRINO_APPLE_COUNTER_VIDEO_SAMPLE_SERIAL: .videoSampleSerial
      case KIRINO_APPLE_COUNTER_VIDEO_FRAME_SERIAL: .videoFrameSerial
      case KIRINO_APPLE_COUNTER_INPUT_BYTES: .inputBytes
      default: .unknown
      }
  }
}
