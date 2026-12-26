// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

public enum VideoFieldOrder: Sendable, Equatable {
  case unknown, progressive, topFieldFirst, bottomFieldFirst

  init(_ value: KirinoFieldOrder) {
    switch value {
    case KIRINO_FIELD_PROGRESSIVE: self = .progressive
    case KIRINO_FIELD_TOP_FIRST: self = .topFieldFirst
    case KIRINO_FIELD_BOTTOM_FIRST: self = .bottomFieldFirst
    default: self = .unknown
    }
  }
}

public enum VideoDecodeMode: Sendable, Equatable {
  case unknown, software, hardware

  init(_ value: KirinoVideoDecodeMode) {
    switch value {
    case KIRINO_VIDEO_DECODE_SOFTWARE: self = .software
    case KIRINO_VIDEO_DECODE_HARDWARE: self = .hardware
    default: self = .unknown
    }
  }
}

public struct DecodedVideoStatistics: Sendable, Equatable {
  public let trackID: PlaybackTrackID
  public let configurationRevision, formatID: UInt64
  public let codec: PlaybackTrack.Codec
  public let codecMetadata: TrackCodecMetadata?
  public let nominalFrameRate: TrackFrameRate?
  public let bitDepth: Int32?
  public let fieldOrder: VideoFieldOrder
  public let decodeMode: VideoDecodeMode

  init?(_ value: KirinoDecodedTrackFormat, epoch: UInt64) {
    guard value.track.value != 0, value.epoch == epoch else { return nil }
    trackID = PlaybackTrackID(value.track)
    configurationRevision = value.configuration_revision
    formatID = value.format_id
    codec = PlaybackTrack.Codec(value.codec)
    codecMetadata = TrackCodecMetadata(value.codec_metadata)
    nominalFrameRate = TrackFrameRate(value.nominal_frame_rate)
    bitDepth = value.bit_depth > 0 ? value.bit_depth : nil
    fieldOrder = VideoFieldOrder(value.field_order)
    decodeMode = VideoDecodeMode(value.video_decode_mode)
  }
}

/// How decoded video becomes output pictures.
public enum VideoProcessing: Sendable, Hashable {
  /// Progressive video, output as decoded.
  case progressive
  /// Interlaced video, interpolated by the session's method and output rate.
  case deinterlaced(DeinterlaceMode.Algorithm, output: DeinterlaceMode.Output)
  /// Film pictures restored from 3:2 pulldown.
  case inverseTelecine

  init?(_ value: KirinoAppleVideoProcessing, mode: DeinterlaceMode) {
    switch value {
    case KIRINO_APPLE_VIDEO_PROCESSING_PROGRESSIVE: self = .progressive
    case KIRINO_APPLE_VIDEO_PROCESSING_DEINTERLACED:
      self = .deinterlaced(mode.algorithm, output: mode.output)
    case KIRINO_APPLE_VIDEO_PROCESSING_INVERSE_TELECINE: self = .inverseTelecine
    default: return nil
    }
  }
}

public struct DecodedAudioStatistics: Sendable, Equatable {
  public let trackID: PlaybackTrackID
  public let configurationRevision, formatID: UInt64
  public let codec: PlaybackTrack.Codec
  public let codecMetadata: TrackCodecMetadata?

  init?(_ value: KirinoDecodedTrackFormat, epoch: UInt64) {
    guard value.track.value != 0, value.epoch == epoch else { return nil }
    trackID = PlaybackTrackID(value.track)
    configurationRevision = value.configuration_revision
    formatID = value.format_id
    codec = PlaybackTrack.Codec(value.codec)
    codecMetadata = TrackCodecMetadata(value.codec_metadata)
  }
}

public struct TrackBitrate: Sendable, Equatable {
  public let trackID: PlaybackTrackID
  public let serviceID: PlaybackServiceID
  public let observation: AcquisitionIdentity
  public let configurationRevision: UInt64
  public let intervalStart, intervalEnd: PlaybackTime
  public let payloadBytes: UInt64
  public let bitsPerSecond: Double

  init(_ value: KirinoTrackBitrate) {
    trackID = PlaybackTrackID(value.track)
    serviceID = PlaybackServiceID(value.service)
    observation = AcquisitionIdentity(value.observation)
    configurationRevision = value.configuration_revision
    intervalStart = PlaybackTime(
      value: value.begin_us, timescale: 1_000_000, epoch: value.epoch, valid: true)
    intervalEnd = PlaybackTime(
      value: value.end_us, timescale: 1_000_000, epoch: value.epoch, valid: true)
    payloadBytes = value.payload_bytes
    bitsPerSecond = value.bits_per_second
  }
}

public struct PlaybackStatistics: Sendable, Equatable {
  public let sourceID: PlaybackSourceID?
  public let generation, epoch: UInt64
  public let nativeEpoch: UInt64?
  public let decodedAudio: DecodedAudioStatistics?
  public let decodedVideo: DecodedVideoStatistics?
  /// The most recently processed picture, slightly ahead of the displayed one. Nil until
  /// the current video produces a picture. With inverse telecine enabled, `deinterlaced`
  /// means it does not apply to that picture.
  public let videoProcessing: VideoProcessing?
  public let trackBitrates: [TrackBitrate]
}

struct WorkerPlaybackStatistics: Sendable {
  let generation, nativeEpoch, catalogRevision: UInt64
  let audioRevision, videoRevision: UInt64
  let serviceID: PlaybackServiceID
  let observation: AcquisitionIdentity
  let decodedAudio: DecodedAudioStatistics?
  let decodedVideo: DecodedVideoStatistics?
  let videoProcessing: VideoProcessing?
  let trackBitrates: [TrackBitrate]

  init(
    generation: UInt64, native: KirinoApplePlaybackStatistics, deinterlace: DeinterlaceMode,
    trackBitrates: [TrackBitrate]
  ) {
    self.generation = generation
    nativeEpoch = native.epoch
    catalogRevision = native.catalog_revision
    audioRevision = native.audio_revision
    videoRevision = native.video_revision
    serviceID = PlaybackServiceID(native.service)
    observation = AcquisitionIdentity(native.observation)
    decodedAudio = DecodedAudioStatistics(native.audio, epoch: native.epoch)
    decodedVideo = DecodedVideoStatistics(native.video, epoch: native.epoch)
    videoProcessing = VideoProcessing(native.video_processing, mode: deinterlace)
    self.trackBitrates = trackBitrates
  }
}
