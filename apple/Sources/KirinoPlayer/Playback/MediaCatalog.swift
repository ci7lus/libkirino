// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum CaptionProfile: Sendable, Equatable {
  case unknown, profileA, profileC
  init(_ value: KirinoCaptionProfile) {
    switch value {
    case KIRINO_CAPTION_PROFILE_A: self = .profileA
    case KIRINO_CAPTION_PROFILE_C: self = .profileC
    default: self = .unknown
    }
  }
}
public struct PlaybackServiceID: Sendable, Hashable, Codable {
  public let sourceID: PlaybackSourceID
  public let value: UInt64
  init(_ value: KirinoServiceID) {
    sourceID = PlaybackSourceID(value: value.source.value)
    self.value = value.value
  }
  init(sourceID: PlaybackSourceID, value: UInt64) {
    self.sourceID = sourceID
    self.value = value
  }
  var native: KirinoServiceID {
    KirinoServiceID(source: KirinoSourceID(value: sourceID.value), value: value)
  }
}
public struct PlaybackTrackID: Sendable, Hashable, Codable {
  public let sourceID: PlaybackSourceID
  public let value: UInt64
  init(_ value: KirinoTrackID) {
    sourceID = PlaybackSourceID(value: value.source.value)
    self.value = value.value
  }
  init(sourceID: PlaybackSourceID, value: UInt64) {
    self.sourceID = sourceID
    self.value = value
  }
  var native: KirinoTrackID {
    KirinoTrackID(source: KirinoSourceID(value: sourceID.value), value: value)
  }
}
public enum PlaybackServiceSelector: Sendable, Equatable {
  case automatic
  case ts(serviceID: UInt16)
  case canonical(PlaybackServiceID)
  var native: KirinoServiceSelector {
    var value = KirinoServiceSelector()
    switch self {
    case .automatic: value.kind = KIRINO_SERVICE_AUTOMATIC.rawValue
    case .ts(let serviceID):
      value.kind = KIRINO_SERVICE_TS.rawValue
      value.value.ts_service_id = serviceID
    case .canonical(let service):
      value.kind = KIRINO_SERVICE_CANONICAL.rawValue
      value.value.canonical = service.native
    }
    return value
  }
  var isValid: Bool {
    switch self {
    case .automatic: true
    case .ts(let value): value != 0
    case .canonical(let value): value.sourceID.value != 0 && value.value != 0
    }
  }
}
public struct ServiceSelectionInformation: Sendable, Equatable {
  public let acquisition: AcquisitionValue
  public let selectedService: PlaybackServiceID?
  public let observation: AcquisitionIdentity?
  init(_ value: KirinoServiceSelectionInfo = .init()) {
    acquisition = AcquisitionValue(
      state: InformationState(value.acquisition), reasons: value.acquisition.reasons)
    selectedService =
      value.selected_service.value == 0 ? nil : PlaybackServiceID(value.selected_service)
    observation =
      value.observation.acquisition_epoch == 0 ? nil : AcquisitionIdentity(value.observation)
  }
}
public enum MetadataEvidence: Sendable, Equatable {
  case unknown, declared, header, backend, decoded
  init(_ value: KirinoMetadataEvidence) {
    switch value {
    case KIRINO_EVIDENCE_DECLARED: self = .declared
    case KIRINO_EVIDENCE_HEADER: self = .header
    case KIRINO_EVIDENCE_BACKEND: self = .backend
    case KIRINO_EVIDENCE_DECODED: self = .decoded
    default: self = .unknown
    }
  }
}
public struct TrackCapability: Sendable, Equatable {
  public enum State: Sendable, Equatable { case unknown, pending, available, unsupported }
  public struct Reasons: OptionSet, Sendable, Equatable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }
    public static let unknownCodec = Reasons(rawValue: 1)
    public static let backend = Reasons(rawValue: 2)
    public static let header = Reasons(rawValue: 4)
    public static let output = Reasons(rawValue: 8)
    public static let format = Reasons(rawValue: 16)
    public static let bootstrap = Reasons(rawValue: 32)
  }
  public let state: State
  public let reasons: Reasons
  init(_ value: KirinoCapability = KirinoCapability()) {
    switch value.state {
    case KIRINO_CAPABILITY_PENDING: state = .pending
    case KIRINO_CAPABILITY_AVAILABLE: state = .available
    case KIRINO_CAPABILITY_UNSUPPORTED: state = .unsupported
    default: state = .unknown
    }
    reasons = Reasons(rawValue: value.reasons)
  }
}
enum ObservedVideoDecode: Sendable, Equatable {
  case delivered, refused
  var capability: KirinoCapability {
    self == .delivered
      ? KirinoCapability(state: KIRINO_CAPABILITY_AVAILABLE, reasons: 0)
      : KirinoCapability(
        state: KIRINO_CAPABILITY_UNSUPPORTED, reasons: UInt32(KIRINO_CAPABILITY_REASON_FORMAT))
  }
}
public struct TransportCapabilitySnapshot: Sendable, Equatable {
  public let identify, analyze, decode, display, save: TrackCapability
  init(
    identify: TrackCapability, analyze: TrackCapability, decode: TrackCapability,
    display: TrackCapability, save: TrackCapability
  ) {
    self.identify = identify
    self.analyze = analyze
    self.decode = decode
    self.display = display
    self.save = save
  }
  init(_ value: KirinoTransportCapabilities = .init()) {
    identify = TrackCapability(value.identify)
    analyze = TrackCapability(value.analyze)
    decode = TrackCapability(value.decode)
    display = TrackCapability(value.display)
    save = TrackCapability(value.save)
  }
  init(analysis: OpaquePointer) {
    var value = KirinoTransportCapabilities()
    kirino_analysis_transport_capabilities(analysis, &value)
    self.init(value)
  }
  /// The result of decoding this source, which the transport alone cannot tell.
  func observing(videoDecode: ObservedVideoDecode?) -> TransportCapabilitySnapshot {
    guard let videoDecode else { return self }
    let decoded = TrackCapability(videoDecode.capability)
    return TransportCapabilitySnapshot(
      identify: identify, analyze: analyze, decode: decoded, display: decoded, save: save)
  }
}
public struct TrackLanguage: Sendable, Equatable {
  public let rawCode: [UInt8]
  public let code: String?
  public let secondary: Bool
  public let audioType: UInt8
  init(_ value: KirinoLanguageView) {
    rawCode = [
      UInt8(bitPattern: value.code.0), UInt8(bitPattern: value.code.1),
      UInt8(bitPattern: value.code.2),
    ]
    code =
      rawCode.allSatisfy({ (65...90).contains($0) || (97...122).contains($0) })
      ? String(bytes: rawCode, encoding: .ascii) : nil
    secondary = value.secondary
    audioType = value.audio_type
  }
}
public struct TrackAudioMetadata: Sendable, Equatable {
  public enum Layout: Sendable, Equatable {
    case unknown, mono, stereo, dualMono, surround51, other
    init(_ value: KirinoAudioPresentationLayout) {
      switch value {
      case KIRINO_AUDIO_MONO: self = .mono
      case KIRINO_AUDIO_STEREO: self = .stereo
      case KIRINO_AUDIO_DUAL_MONO: self = .dualMono
      case KIRINO_AUDIO_SURROUND_5_1: self = .surround51
      case KIRINO_AUDIO_LAYOUT_OTHER: self = .other
      default: self = .unknown
      }
    }
  }
  public let layout: Layout
  public let declaredLayout: Layout
  public let channels: UInt32?
  public let sampleRate: UInt32?
  public let channelMask: UInt64?
  public let mainComponent: Bool?
  public let evidence: MetadataEvidence
  init(_ value: KirinoAudioMetadata) {
    layout = Layout(value.layout)
    declaredLayout = Layout(value.declared_layout)
    channels = value.channels > 0 ? value.channels : nil
    sampleRate = value.sample_rate > 0 ? value.sample_rate : nil
    channelMask = value.channel_mask > 0 ? value.channel_mask : nil
    mainComponent = value.has_main_component ? value.main_component : nil
    evidence = MetadataEvidence(value.evidence)
  }
}
public struct TrackFrameRate: Sendable, Equatable {
  public let numerator: Int32
  public let denominator: Int32
  public let evidence: MetadataEvidence

  public var framesPerSecond: Double { Double(numerator) / Double(denominator) }

  init?(_ value: KirinoFrameRateMetadata) {
    guard value.numerator > 0, value.denominator > 0 else { return nil }
    numerator = value.numerator
    denominator = value.denominator
    evidence = MetadataEvidence(value.evidence)
  }
}

public struct TrackCodecMetadata: Sendable, Equatable {
  public let profileID: Int32?
  public let profileName: String?
  public let levelID: Int32?
  public let levelName: String?
  public let evidence: MetadataEvidence

  init?(_ value: KirinoCodecMetadata) {
    guard value.has_profile || value.has_level else { return nil }
    profileID = value.has_profile ? value.profile_id : nil
    profileName = value.profile_name.map { String(cString: $0) }
    levelID = value.has_level ? value.level_id : nil
    if let name = value.level_name {
      levelName = String(cString: name)
    } else if value.has_level {
      levelName = "\(value.level_major).\(value.level_minor)"
    } else {
      levelName = nil
    }
    evidence = MetadataEvidence(value.evidence)
  }
}

public struct TrackVideoMetadata: Sendable, Equatable {
  public let nominalFrameRate: TrackFrameRate?
  public let width: Int32?
  public let height: Int32?
  public let sarNumerator: Int32?
  public let sarDenominator: Int32?
  public let colorPrimaries: UInt16?
  public let transferCharacteristics: UInt16?
  public let matrixCoefficients: UInt16?
  public let colorRange: UInt8?
  public let dimensionsEvidence: MetadataEvidence
  public let sarEvidence: MetadataEvidence
  public let colorEvidence: MetadataEvidence
  init(_ value: KirinoVideoMetadata) {
    nominalFrameRate = TrackFrameRate(value.nominal_frame_rate)
    width = value.width > 0 ? value.width : nil
    height = value.height > 0 ? value.height : nil
    sarNumerator = value.sar_num > 0 ? value.sar_num : nil
    sarDenominator = value.sar_den > 0 ? value.sar_den : nil
    colorPrimaries = value.color_primaries > 0 ? value.color_primaries : nil
    transferCharacteristics =
      value.transfer_characteristics > 0 ? value.transfer_characteristics : nil
    matrixCoefficients = value.matrix_coefficients > 0 ? value.matrix_coefficients : nil
    colorRange = value.color_range > 0 ? value.color_range : nil
    dimensionsEvidence = MetadataEvidence(value.dimensions_evidence)
    sarEvidence = MetadataEvidence(value.sar_evidence)
    colorEvidence = MetadataEvidence(value.color_evidence)
  }
}
public struct TSTrackInformation: Sendable, Equatable {
  public let originalNetworkID: UInt16?
  public let transportStreamID: UInt16
  public let serviceID: UInt16
  public let pmtPID: UInt16
  public let pid: UInt16
  public let streamType: UInt8
  init(_ value: KirinoTSTrackView) {
    originalNetworkID = value.has_original_network_id ? value.original_network_id : nil
    transportStreamID = value.transport_stream_id
    serviceID = value.service_id
    pmtPID = value.pmt_pid
    pid = value.pid
    streamType = value.stream_type
  }
}
public enum CaptionFormat: Sendable, Equatable {
  case unknown, b24, b62
  init(_ value: KirinoCaptionFormat) {
    switch value {
    case KIRINO_CAPTION_FORMAT_B24: self = .b24
    case KIRINO_CAPTION_FORMAT_B62: self = .b62
    default: self = .unknown
    }
  }
}
public struct MMTTrackInformation: Sendable, Equatable {
  public let context: MMTContext
  public let packageID: Data
  public let assetID: Data
  public let packetID: UInt16
  private let storage: InformationStorage?
  init(_ value: KirinoMMTTrackView, storage: InformationStorage? = nil) {
    self.storage = storage
    context = MMTContext(value.context, storage: storage)
    packageID = informationData(
      pointer: value.package_id.data, count: value.package_id.size, storage: storage)
    assetID = informationData(
      pointer: value.asset_id.data, count: value.asset_id.size, storage: storage)
    packetID = value.packet_id
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.context == rhs.context && lhs.packageID == rhs.packageID
      && lhs.assetID == rhs.assetID && lhs.packetID == rhs.packetID
  }
}
public enum TrackTransport: Sendable, Equatable {
  case unknown
  case ts(TSTrackInformation)
  case mmt(MMTTrackInformation)
  public var tsInformation: TSTrackInformation? {
    if case .ts(let value) = self { return value }
    return nil
  }
  init(_ value: KirinoTrackTransportView, storage: InformationStorage? = nil) {
    switch value.kind {
    case KIRINO_TRANSPORT_TS: self = .ts(TSTrackInformation(value.value.ts))
    case KIRINO_TRANSPORT_MMT: self = .mmt(MMTTrackInformation(value.value.mmt, storage: storage))
    default: self = .unknown
    }
  }
}
extension PlaybackTrack {
  init(_ value: KirinoMediaTrackView) {
    let kind: Kind
    switch value.kind {
    case KIRINO_MEDIA_VIDEO: kind = .video
    case KIRINO_MEDIA_AUDIO: kind = .audio
    case KIRINO_MEDIA_CAPTION: kind = .caption
    default: kind = .unknown
    }
    self.init(
      id: PlaybackTrackID(value.id), kind: kind, codec: Codec(value.codec),
      observedOffset: value.observed_offset,
      componentTag: value.has_component_tag ? value.component_tag : nil,
      captionPlane: CaptionPlane(value.caption_plane),
      captionProfile: CaptionProfile(value.caption_profile),
      captionFormat: CaptionFormat(value.caption_format),
      dataComponentID: value.has_data_component_id ? value.data_component_id : nil,
      captionTiming: value.has_caption_timing ? value.caption_timing : nil,
      captionSubtitleTag: value.has_caption_subtitle_tag ? value.caption_subtitle_tag : nil,
      languages: UnsafeBufferPointer(start: value.languages, count: value.language_count).map(
        TrackLanguage.init),
      audio: kind == .audio ? TrackAudioMetadata(value.audio) : nil,
      video: kind == .video ? TrackVideoMetadata(value.video) : nil,
      codecMetadata: TrackCodecMetadata(value.codec_metadata),
      demux: TrackCapability(value.demux), decode: TrackCapability(value.decode),
      output: TrackCapability(value.output), selection: TrackCapability(value.selection),
      transport: TrackTransport(value.transport))
  }
}
extension PlaybackTrack.Codec {
  init(_ codec: KirinoCodec) {
    switch codec {
    case KIRINO_CODEC_MPEG2VIDEO: self = .mpeg2
    case KIRINO_CODEC_H264: self = .h264
    case KIRINO_CODEC_AAC: self = .aac
    case KIRINO_CODEC_ARIB_CAPTION: self = .b24
    case KIRINO_CODEC_HEVC: self = .hevc
    case KIRINO_CODEC_AAC_LATM: self = .aacLatm
    case KIRINO_CODEC_B62: self = .b62
    default: self = .unknown
    }
  }
}
extension PlaybackCatalog {
  init(native: OpaquePointer, capabilities: InputCapabilitySnapshot) {
    let value = kirino_media_catalog_view(native)!.pointee
    let tracks = UnsafeBufferPointer(start: value.tracks, count: value.track_count)
      .filter {
        $0.service.value == value.selected_service.value
          && $0.service.source.value == value.source.value
      }
      .map(PlaybackTrack.init)
    let service = UnsafeBufferPointer(start: value.services, count: value.service_count).first {
      $0.selected
    }
    self.init(
      serviceID: PlaybackServiceID(value.selected_service), tracks: tracks,
      capabilities: capabilities,
      tsServiceID: service?.transport.kind == KIRINO_TRANSPORT_TS
        ? service?.transport.value.ts.service_id : nil,
      mmtService: service?.transport.kind == KIRINO_TRANSPORT_MMT, revision: value.revision,
      observation: AcquisitionIdentity(value.observation))
  }
}

// This inventory owns only pointer-free selection fields and is immutable after
// construction. Keep it with the catalog so caption clock queries borrow it.
final class NativeSelectionInventory: @unchecked Sendable, Equatable {
  let tracks: [PlaybackTrack]
  let values: [KirinoMediaTrackView]
  init(_ tracks: [PlaybackTrack]) {
    self.tracks = tracks
    values = tracks.map(\.selectionNative)
  }
  static func == (lhs: NativeSelectionInventory, rhs: NativeSelectionInventory) -> Bool {
    lhs === rhs || lhs.tracks == rhs.tracks
  }
}
extension PlaybackTrack {
  var selectionNative: KirinoMediaTrackView {
    var value = KirinoMediaTrackView()
    value.id = id.native
    switch kind {
    case .video: value.kind = KIRINO_MEDIA_VIDEO
    case .audio: value.kind = KIRINO_MEDIA_AUDIO
    case .caption: value.kind = KIRINO_MEDIA_CAPTION
    case .unknown: value.kind = KIRINO_MEDIA_UNKNOWN
    }
    value.has_component_tag = componentTag != nil
    value.component_tag = componentTag ?? 0
    if let ts = transport.tsInformation {
      value.transport.kind = KIRINO_TRANSPORT_TS
      value.transport.value.ts.transport_stream_id = ts.transportStreamID
      value.transport.value.ts.service_id = ts.serviceID
      value.transport.value.ts.has_original_network_id = ts.originalNetworkID != nil
      value.transport.value.ts.original_network_id = ts.originalNetworkID ?? 0
    }
    switch captionPlane {
    case .caption: value.caption_plane = KIRINO_CAPTION_PLANE_CAPTION
    case .superimpose: value.caption_plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE
    case nil: value.caption_plane = KIRINO_CAPTION_PLANE_UNKNOWN
    }
    value.has_caption_subtitle_tag = captionSubtitleTag != nil
    value.caption_subtitle_tag = captionSubtitleTag ?? 0
    return value
  }
}
