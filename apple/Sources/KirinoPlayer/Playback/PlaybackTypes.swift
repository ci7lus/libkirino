// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

public enum PlaybackState: Sendable, Equatable, Codable {
  case idle, preparing, ready, playing, paused, buffering, ended, failed
}
public enum DualMonoSelection: Sendable, Equatable {
  case `default`, main, sub
}
/// Channel layout delivered to the OS. `direct` keeps the decoded channels;
/// `surround51` and `stereo` apply the broadcast ARIB downmix to sources with
/// more channels and pass smaller sources through. `matchingRoute` applies the
/// stereo downmix on a route the audio session reports as stereo without spatial
/// audio, and `direct` otherwise, following route changes.
public enum AudioOutputMode: Sendable, Equatable {
  case direct, surround51, stereo, matchingRoute
  func resolved(on route: AudioRouteSnapshot?) -> AudioOutputMode {
    guard self == .matchingRoute else { return self }
    guard let route, route.outputChannels > 0, route.outputChannels < 6, !route.spatialAudioEnabled
    else { return .direct }
    return .stereo
  }
}
public enum CaptionPlane: Sendable, Hashable {
  case caption, superimpose
  init?(_ value: KirinoCaptionPlane) {
    switch value {
    case KIRINO_CAPTION_PLANE_CAPTION: self = .caption
    case KIRINO_CAPTION_PLANE_SUPERIMPOSE: self = .superimpose
    default: return nil
    }
  }
}
public struct PlaybackTime: Sendable, Equatable, Codable {
  private enum CodingKeys: String, CodingKey { case value, timescale, epoch, valid }

  public let value: Int64
  public let timescale: Int32
  public let epoch: UInt64
  public let valid: Bool
  public init(value: Int64, timescale: Int32, epoch: UInt64 = 0, valid: Bool = true) {
    self.value = value
    self.timescale = timescale
    self.epoch = epoch
    self.valid = valid && timescale > 0
  }
  public init(from decoder: any Decoder) throws {
    let fields = try decoder.container(keyedBy: CodingKeys.self)
    self.init(
      value: try fields.decode(Int64.self, forKey: .value),
      timescale: try fields.decode(Int32.self, forKey: .timescale),
      epoch: try fields.decode(UInt64.self, forKey: .epoch),
      valid: try fields.decode(Bool.self, forKey: .valid))
  }
  public static let invalid = PlaybackTime(value: 0, timescale: 0, valid: false)
  var cmTime: CMTime { valid ? CMTime(value: value, timescale: timescale) : .invalid }
  init(_ time: CMTime, epoch: UInt64) {
    self.init(value: time.value, timescale: time.timescale, epoch: epoch, valid: time.isNumeric)
  }
}
public struct AudioDownmixCapabilities: Sendable, Equatable {
  public let surround51, stereo: Bool
}
public struct PlaybackTrack: Sendable, Equatable {
  public enum Kind: Sendable, Equatable { case unknown, video, audio, caption }
  public enum Codec: Sendable, Equatable { case unknown, mpeg2, h264, aac, b24, hevc, aacLatm, b62 }
  public let id: PlaybackTrackID
  public let observedOffset: UInt64
  public let kind: Kind
  public let codec: Codec
  public let codecMetadata: TrackCodecMetadata?
  public let componentTag: UInt16?
  public let captionPlane: CaptionPlane?
  public let captionFormat: CaptionFormat
  public let captionProfile: CaptionProfile
  public let dataComponentID: UInt16?
  public let captionTiming: UInt8?
  /// ARIB STD-B60 subtitle_tag of a B62 asset. Nil for B24.
  public let captionSubtitleTag: UInt8?
  public let languages: [TrackLanguage]
  public let audio: TrackAudioMetadata?
  public let video: TrackVideoMetadata?
  /// Which output modes change this audio track's channels. Decode support is
  /// `decode`; the OS spatialization request and route are in the audio session update.
  public var audioDownmix: AudioDownmixCapabilities? {
    audio?.channels.map { AudioDownmixCapabilities(surround51: $0 > 6, stereo: $0 > 2) }
  }
  public let demux: TrackCapability
  public let decode: TrackCapability
  public let output: TrackCapability
  public let selection: TrackCapability
  public let transport: TrackTransport
  init(
    id: PlaybackTrackID, kind: Kind, codec: Codec, observedOffset: UInt64 = 0,
    componentTag: UInt16? = nil, captionPlane: CaptionPlane? = nil,
    captionProfile: CaptionProfile = .unknown, captionFormat: CaptionFormat? = nil,
    dataComponentID: UInt16? = nil, captionTiming: UInt8? = nil, captionSubtitleTag: UInt8? = nil,
    languages: [TrackLanguage] = [], audio: TrackAudioMetadata? = nil,
    video: TrackVideoMetadata? = nil, codecMetadata: TrackCodecMetadata? = nil,
    demux: TrackCapability = TrackCapability(), decode: TrackCapability = TrackCapability(),
    output: TrackCapability = TrackCapability(), selection: TrackCapability = TrackCapability(),
    transport: TrackTransport = .unknown
  ) {
    self.id = id
    self.kind = kind
    self.codec = codec
    self.codecMetadata = codecMetadata
    self.componentTag = componentTag
    self.captionPlane = captionPlane
    self.captionSubtitleTag = captionSubtitleTag
    self.captionProfile = captionProfile
    self.captionFormat = captionFormat ?? (codec == .b24 ? .b24 : codec == .b62 ? .b62 : .unknown)
    self.dataComponentID = dataComponentID
    self.captionTiming = captionTiming
    self.observedOffset = observedOffset
    self.languages = languages
    self.audio = audio
    self.video = video
    self.demux = demux
    self.decode = decode
    self.output = output
    self.selection = selection
    self.transport = transport
  }
}
public struct PlaybackCatalog: Sendable, Equatable {
  public let serviceID: PlaybackServiceID
  public let tsServiceID: UInt16?
  /// The selected service is carried by MMT, which seeks a time by an
  /// estimated byte position.
  let mmtService: Bool
  public let revision: UInt64
  public let observation: AcquisitionIdentity
  public var tracks: [PlaybackTrack] { selectionInventory.tracks }
  let selectionInventory: NativeSelectionInventory
  public let capabilities: InputCapabilitySnapshot
  public var sourceID: PlaybackSourceID { capabilities.sourceID }
  public var finite: Bool { capabilities.finite }
  public var seekable: Bool { capabilities.timeSeek == .available }
  public var byteLength: UInt64? { capabilities.byteLength }
  init(
    serviceID: PlaybackServiceID, tracks: [PlaybackTrack],
    capabilities: InputCapabilitySnapshot,
    tsServiceID: UInt16? = nil, mmtService: Bool = false, revision: UInt64 = 1,
    observation: AcquisitionIdentity? = nil,
    selectionInventory: NativeSelectionInventory? = nil
  ) {
    self.serviceID = serviceID
    self.selectionInventory = selectionInventory ?? NativeSelectionInventory(tracks)
    self.capabilities = capabilities
    self.tsServiceID = tsServiceID
    self.mmtService = mmtService
    self.revision = revision
    self.observation =
      observation ?? AcquisitionIdentity(source: capabilities.sourceID, acquisitionEpoch: 1)
  }
  func updating(capabilities: InputCapabilitySnapshot) -> PlaybackCatalog {
    PlaybackCatalog(
      serviceID: serviceID, tracks: tracks, capabilities: capabilities,
      tsServiceID: tsServiceID, mmtService: mmtService, revision: revision,
      observation: observation,
      selectionInventory: selectionInventory)
  }
}
public enum PlaybackFailure: Error, Sendable, Equatable {
  case cancelled, unavailableService, unsupported, invalidState, invalidValue, sourceChanged
  case dvr(DVRFailure)
  case failed(code: Int32)
  case limit
}
public struct SeekResult: Sendable, Equatable {
  public let requested: PlaybackTime
  public let actual: PlaybackPositionSnapshot
}
extension PlaybackDiagnostic {
  /// The decoder reported that it cannot handle the video's format.
  var refusedVideoFormat: Bool {
    guard case .budget(let exceeded) = cause, case .decoder(let reason) = exceeded.budget else {
      return false
    }
    return reason == .codecUnavailable || reason == .profileUnsupported
      || reason == .pixelFormatUnsupported
  }
}
public struct PlaybackDiagnostic: Sendable, Equatable {
  public let code: Int32
  public let recoverable: Bool
  public let cause: PlaybackDiagnosticCause?
  public let dvrContext: DVRFailureContext?
  public let origin: PlaybackDiagnosticOrigin
  public let context: PlaybackFailureContext?
  public init(
    code: Int32, recoverable: Bool, cause: PlaybackDiagnosticCause? = nil,
    origin: PlaybackDiagnosticOrigin = .unknown, context: PlaybackFailureContext? = nil,
    dvrContext: DVRFailureContext? = nil
  ) {
    self.code = code
    self.recoverable = recoverable
    self.cause = cause
    self.dvrContext = dvrContext
    self.origin = origin
    self.context = context
  }
}
public enum PlaybackEvent: Sendable, Equatable {
  case state(PlaybackState)
  case catalog(PlaybackCatalog)
  case capabilities(InputCapabilitySnapshot)
  /// A diagnostic that playback continued after.
  case diagnostic(PlaybackDiagnostic)
  /// Sent once after `.state(.failed)` with the evidence of the failure.
  case failure(PlaybackFailureReport)
  case audioSelection(SelectionSnapshot)
  case videoSelection(SelectionSnapshot)
  case commercialSkip(CommercialSkipEvent)
}
/// How interlaced video becomes progressive output. Progressive video is unaffected.
public struct DeinterlaceMode: Sendable, Hashable {
  public enum Algorithm: Sendable, Hashable, CaseIterable {
    /// VideoToolbox YADIF. This is the default.
    case yadif
    /// Motion-adaptive BWDIF for 8-bit SDR video on Metal.
    case bwdif
  }
  /// `perField` outputs one picture per field, 59.94 Hz from 1080i. `perFrame` outputs
  /// one picture per frame, built from its first field, 29.97 Hz from 1080i. It runs the
  /// deinterlacer and presents half as many pictures. Each output covers its own
  /// interval, so A/V sync does not change.
  public enum Output: Sendable, Hashable, CaseIterable { case perField, perFrame }
  public let algorithm: Algorithm
  public let output: Output
  /// Restore 24000/1001 progressive pictures per second only during stable
  /// 3:2 pulldown. Otherwise use the selected algorithm and output rate.
  public let inverseTelecine: Bool
  public init(
    _ algorithm: Algorithm = .yadif, output: Output = .perField, inverseTelecine: Bool = false
  ) {
    self.algorithm = algorithm
    self.output = output
    self.inverseTelecine = inverseTelecine
  }
  var native: KirinoAppleDeinterlace {
    let algorithm =
      switch algorithm {
      case .yadif: KIRINO_APPLE_DEINTERLACE_YADIF
      case .bwdif: KIRINO_APPLE_DEINTERLACE_BWDIF
      }
    let output =
      switch output {
      case .perField: KIRINO_APPLE_DEINTERLACE_PER_FIELD
      case .perFrame: KIRINO_APPLE_DEINTERLACE_PER_FRAME
      }
    return KirinoAppleDeinterlace(
      algorithm: algorithm, output: output, inverse_telecine: inverseTelecine)
  }
}

struct MediaSourceStamp: Sendable, Equatable {
  let sourceID: UInt64
  let observationEpoch: UInt64
  let offset: Int64
  let workerGeneration: UInt64
  let nativeEpoch: UInt64
  let trackRevision: UInt64
  let pts: PlaybackTime
  let duration: PlaybackTime
  init(
    _ native: KirinoSourcePosition, workerGeneration: UInt64, nativeEpoch: UInt64,
    trackRevision: UInt64, pts: PlaybackTime, duration: PlaybackTime
  ) {
    sourceID = native.observation.source.value
    observationEpoch = native.observation.acquisition_epoch
    offset = native.physical_offset
    self.workerGeneration = workerGeneration
    self.nativeEpoch = nativeEpoch
    self.trackRevision = trackRevision
    self.pts = pts
    self.duration = duration
  }
}

final class OwnedMedia: @unchecked Sendable {
  let sample: CMSampleBuffer
  let sourceStamp: MediaSourceStamp?
  let clockProof: NativeClockProof?
  let captionGeometry: CaptionVideoGeometry?
  let kind: PlaybackTrack.Kind
  let trackID: PlaybackTrackID
  let nativeEpoch: UInt64
  let formatID: UInt64
  let bytes: Int
  let audioCopyBytes: Int
  let audioCopyFailure: PlaybackFailure?
  let audioRevision: UInt64
  let videoRevision: UInt64
  let workerGeneration: UInt64?
  let sampleID: VideoSampleIdentity?
  let videoSoftwareDecoded: Bool
  private let staging: MediaReservation?
  var sharedStaged: Bool { staging?.staged ?? true }
  func releaseStaging() { staging?.release() }
  func releasePiPStaging() { staging?.releasePiP() }
  init(
    sample: CMSampleBuffer, kind: PlaybackTrack.Kind, trackID: PlaybackTrackID,
    nativeEpoch: UInt64,
    formatID: UInt64, bytes: Int, audioRevision: UInt64 = 0, videoRevision: UInt64 = 0,
    workerGeneration: UInt64? = nil, sampleID: VideoSampleIdentity? = nil,
    clockProof: NativeClockProof? = nil, sourceStamp: MediaSourceStamp? = nil,
    staging: MediaReservation? = nil,
    videoSoftwareDecoded: Bool = false
  ) {
    self.sample = sample
    self.videoSoftwareDecoded = videoSoftwareDecoded
    captionGeometry = kind == .video ? CaptionVideoGeometry.read(sample) : nil
    self.sampleID = sampleID
    let image = CMSampleBufferGetImageBuffer(sample)
    let metadata = image.flatMap {
      CVBufferCopyAttachment($0, "org.libkirino.presentation" as CFString, nil)
        as? [String: NSNumber]
    }
    self.workerGeneration = workerGeneration ?? metadata?["workerGeneration"]?.uint64Value
    self.staging = staging
    self.clockProof = clockProof
    self.sourceStamp = sourceStamp
    self.kind = kind
    self.trackID = trackID
    self.nativeEpoch = nativeEpoch
    self.formatID = formatID
    self.bytes = bytes
    if kind == .audio {
      var cost = 0
      let status = kirino_apple_audio_copy_cost(sample, &cost)
      audioCopyBytes = cost
      audioCopyFailure =
        status == KIRINO_OK
        ? nil
        : status == KIRINO_LIMIT
          ? .limit
          : status == KIRINO_UNSUPPORTED
            ? .unsupported : .failed(code: Int32(status.rawValue))
    } else {
      audioCopyBytes = 0
      audioCopyFailure = nil
    }
    self.audioRevision = audioRevision
    self.videoRevision = videoRevision
  }
}

struct WorkerMetrics: Sendable, Equatable {
  let producedAudioBuffers, producedVideoFrames, discardedVideoOffers: UInt64
  let invalidData, videoRecoveryLimits: UInt64
  let peakAudioPacketBytes, peakVideoPacketBytes: Int
  let peakAudioPacketCount, peakVideoPacketCount: Int
  init(_ native: KirinoAppleStepView = KirinoAppleStepView()) {
    producedAudioBuffers = native.produced_audio_buffers
    producedVideoFrames = native.produced_video_frames
    discardedVideoOffers = native.discarded_video_offers
    invalidData = native.invalid_data
    videoRecoveryLimits = native.video_recovery_limits
    peakAudioPacketBytes = native.peak_audio_packet_bytes
    peakVideoPacketBytes = native.peak_video_packet_bytes
    peakAudioPacketCount = native.peak_audio_packet_count
    peakVideoPacketCount = native.peak_video_packet_count
  }
}
struct WorkerProgress: Sendable {
  var seekRate: RecordingSeekRate? = nil
  let epoch: UInt64
  let audioDrained, videoDrained: Bool
  let inputBytes: UInt64
  let audioRevision, videoRevision: UInt64
  let videoOverflows: UInt64
  var metrics = WorkerMetrics()
  var epochStart = PlaybackTime.invalid
}
/// Decides which worker progress reaches the session. State changes are delivered at
/// once; byte and produced-media counters change on almost every step, so they are
/// coalesced instead of waking the session for each decoded unit.
struct WorkerProgressGate {
  static let routineInterval: Duration = .milliseconds(250)
  private(set) var last: WorkerProgress?
  private var sentAt: ContinuousClock.Instant?
  private var held: WorkerProgress?
  mutating func consider(_ progress: WorkerProgress, now: ContinuousClock.Instant) -> Bool {
    held = nil
    if let last, let sentAt {
      let urgent =
        last.epoch != progress.epoch
        || last.audioDrained != progress.audioDrained
        || last.videoDrained != progress.videoDrained
        || last.videoOverflows != progress.videoOverflows
        || last.seekRate != progress.seekRate
        || last.metrics.videoRecoveryLimits != progress.metrics.videoRecoveryLimits
        || last.metrics.invalidData != progress.metrics.invalidData
        || (last.metrics.producedAudioBuffers == 0) != (progress.metrics.producedAudioBuffers == 0)
        || (last.metrics.producedVideoFrames == 0) != (progress.metrics.producedVideoFrames == 0)
      let routine = last.inputBytes != progress.inputBytes || last.metrics != progress.metrics
      guard urgent || routine && now - sentAt >= Self.routineInterval else {
        if routine { held = progress }
        return false
      }
    }
    last = progress
    sentAt = now
    return true
  }
  /// Returns a held update so it is not lost when the worker stops stepping.
  mutating func flush(now: ContinuousClock.Instant) -> WorkerProgress? {
    guard let held else { return nil }
    self.held = nil
    last = held
    sentAt = now
    return held
  }
}
enum WorkerSeekStart: Sendable {
  case sample(MediaSourceStamp)
  case end
}
enum WorkerEvent: Sendable {
  case seekPrepared(WorkerSeekStart, generation: UInt64)
  case progress(WorkerProgress, generation: UInt64)
  case audioSelection(TrackSelectionResult, generation: UInt64)
  case videoSelection(TrackSelectionResult, generation: UInt64)
  case captions(CaptionTimeline?, generation: UInt64)
  case catalog(PlaybackCatalog, generation: UInt64)
  case capabilities(InputCapabilitySnapshot, generation: UInt64)
  case media(OwnedMedia, generation: UInt64)
  case diagnostic(PlaybackDiagnostic, generation: UInt64)
  case failed(
    PlaybackFailure, generation: UInt64, diagnostic: PlaybackDiagnostic? = nil,
    worker: PlaybackWorkerFailureState? = nil)
  case ended(generation: UInt64, audioRevision: UInt64? = nil, videoRevision: UInt64? = nil)
  var generation: UInt64 {
    switch self {
    case .seekPrepared(_, let generation), .progress(_, let generation),
      .videoSelection(_, let generation),
      .audioSelection(_, let generation),
      .captions(_, let generation),
      .catalog(_, let generation),
      .capabilities(_, let generation), .media(_, let generation),
      .diagnostic(_, let generation),
      .failed(_, let generation, _, _), .ended(let generation, _, _):
      generation
    }
  }
}
