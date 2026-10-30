// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum InformationState: Sendable, Equatable {
  case unobserved, partial, available, absent, stale, unsupported, limited
  init(_ item: KirinoAcquisitionItem) {
    if item.reasons & UInt32(KIRINO_ACQUISITION_REASON_LIMIT) != 0 {
      self = .limited
      return
    }
    switch item.state {
    case KIRINO_ACQUISITION_PARTIAL: self = .partial
    case KIRINO_ACQUISITION_AVAILABLE: self = .available
    case KIRINO_ACQUISITION_ABSENT: self = .absent
    case KIRINO_ACQUISITION_STALE: self = .stale
    case KIRINO_ACQUISITION_UNSUPPORTED: self = .unsupported
    default: self = .unobserved
    }
  }
}
public struct InformationStamp: Sendable, Equatable {
  public let observation: AcquisitionIdentity?
  public let contentRevision, stateRevision: UInt64
  init(_ s: KirinoAcquisitionSummary = .init(), contentRevision: UInt64? = nil) {
    observation =
      s.observation.acquisition_epoch == 0 ? nil : AcquisitionIdentity(s.observation)
    self.contentRevision = contentRevision ?? s.content_revision
    stateRevision = s.state_revision
  }
}
public struct InputInformationSnapshot: Sendable {
  public let stamp: InformationStamp
  public let state: InformationState
  public let format: InputFormatInformation?
  public let capabilities: InputCapabilitySnapshot?
  public let recordingTime: RecordingTimeInformation?
  public let recordingStart: RecordingStartInformation
  public let selection: ServiceSelectionInformation
}
public struct TrackInformationSnapshot: Sendable {
  public let state: InformationState
  private let storage: InformationStorage?
  init(
    observation: AcquisitionIdentity?, revision: UInt64, tracks: [PlaybackTrack],
    audioSelection: SelectionSnapshot, videoSelection: SelectionSnapshot,
    state: InformationState = .available, storage: InformationStorage? = nil
  ) {
    self.observation = observation
    self.revision = revision
    self.tracks = tracks
    self.audioSelection = audioSelection
    self.videoSelection = videoSelection
    self.state = state
    self.storage = storage
  }
  public let observation: AcquisitionIdentity?
  public let revision: UInt64
  public let tracks: [PlaybackTrack]
  public let audioSelection, videoSelection: SelectionSnapshot
}
final class InformationStorage: @unchecked Sendable {
  let lease: OpaquePointer
  private let onRelease: (@Sendable () -> Void)?
  init(adopting p: OpaquePointer) {
    lease = p
    onRelease = nil
  }
  init?(si: OpaquePointer, bytes: Int, onRelease: (@Sendable () -> Void)? = nil) {
    var out: OpaquePointer?
    guard kirino_si_reserve_copied_bytes(si, bytes, &out) == KIRINO_OK, let out else {
      return nil
    }
    lease = out
    self.onRelease = onRelease
  }
  deinit {
    kirino_information_bytes_release(lease)
    onRelease?()
  }
}
public struct BroadcastText: Sendable {
  public let raw: Data
  public enum Encoding: Sendable, Equatable { case arib, utf8, unknown }
  public let utf8: String?
  public let encoding: Encoding
  public let complete: Bool
  public let invalidCount: Int
  private let storage: InformationStorage
  init(_ v: KirinoSITextView, _ storage: InformationStorage) {
    self.storage = storage
    raw = v.raw.map { Data(bytes: $0, count: v.raw_size) } ?? Data()
    utf8 =
      v.utf8.map {
        String(
          decoding: UnsafeBufferPointer(
            start: UnsafeRawPointer($0).assumingMemoryBound(to: UInt8.self),
            count: v.utf8_size), as: UTF8.self)
      } ?? (v.complete && v.utf8_size == 0 ? "" : nil)
    switch v.encoding {
    case KIRINO_SI_TEXT_ARIB: encoding = .arib
    case KIRINO_SI_TEXT_UTF8: encoding = .utf8
    default: encoding = .unknown
    }
    complete = v.complete
    invalidCount = v.invalid_count
  }
}
public struct BroadcastShortEvent: Sendable {
  public let language: String
  public let name, text: BroadcastText
}
public struct BroadcastExtendedItem: Sendable {
  public let description, value, joinedValue: BroadcastText
  public let firstFragment, lastFragment: UInt8
  public let complete: Bool
}
public struct BroadcastExtendedFragment: Sendable {
  public let language: String
  public let number, lastNumber: UInt8
  public let hasNumbers: Bool
  public let text: BroadcastText
  public let items: [BroadcastExtendedItem]
}
public struct BroadcastExtendedGroup: Sendable {
  public let language: String
  public let declaredLastFragment: UInt8
  public let complete, structurallyValid: Bool
  public let issues: UInt32
  public let items: [BroadcastExtendedItem]
}
public struct BroadcastGenre: Sendable {
  public let level1, level2, user1, user2: UInt8
}
public struct BroadcastDescriptor: Sendable {
  public let tag: UInt8
  public enum Support: UInt32, Sendable { case unknown, supported, unsupported, malformed }
  public enum Profile: UInt32, Sendable { case unchecked, conformant, warning, error }
  public let support: Support
  public let profile: Profile
  public let profileIssues: UInt32
  public let raw: Data
  private let storage: InformationStorage
  init(_ v: KirinoSIDescriptorView, _ storage: InformationStorage) {
    tag = v.tag
    support = Support(rawValue: v.support.rawValue) ?? .unknown
    profile = Profile(rawValue: v.profile.rawValue) ?? .unchecked
    profileIssues = v.profile_issues
    raw = v.raw.map { Data(bytes: $0, count: v.raw_size) } ?? Data()
    self.storage = storage
  }
}
public struct BroadcastTSProgramDetails: Sendable {
  public let shortEvents: [BroadcastShortEvent]
  public let extendedFragments: [BroadcastExtendedFragment]
  public let extendedGroups: [BroadcastExtendedGroup]
  public let descriptors: [BroadcastDescriptor]
  public let rawComplete, textComplete, descriptorsComplete: Bool
  public let invalidTextCount: Int
  private let storage: InformationStorage
  init(_ v: KirinoSITSEventDetailsView, _ storage: InformationStorage) {
    self.storage = storage
    shortEvents = buffer(v.short_events, v.short_event_count).map {
      BroadcastShortEvent(
        language: language($0.language),
        name: BroadcastText($0.name, storage), text: BroadcastText($0.text, storage))
    }
    func item(_ i: KirinoSIExtendedItemView) -> BroadcastExtendedItem {
      BroadcastExtendedItem(
        description: BroadcastText(i.description, storage),
        value: BroadcastText(i.value, storage), joinedValue: BroadcastText(i.joined_value, storage),
        firstFragment: i.first_fragment, lastFragment: i.last_fragment, complete: i.complete)
    }
    extendedFragments = buffer(v.extended_fragments, v.extended_fragment_count).map {
      BroadcastExtendedFragment(
        language: language($0.language), number: $0.number,
        lastNumber: $0.last_number, hasNumbers: $0.has_numbers,
        text: BroadcastText($0.text, storage),
        items: buffer($0.items, $0.item_count).map(item))
    }
    extendedGroups = buffer(v.extended_groups, v.extended_group_count).map {
      BroadcastExtendedGroup(
        language: language($0.language), declaredLastFragment: $0.declared_last_fragment,
        complete: $0.complete, structurallyValid: $0.structurally_valid, issues: $0.issues,
        items: buffer($0.items, $0.item_count).map(item))
    }
    descriptors = buffer(v.descriptors, v.descriptor_count).map { BroadcastDescriptor($0, storage) }
    rawComplete = v.raw_complete
    textComplete = v.text_complete
    descriptorsComplete = v.descriptors_complete
    invalidTextCount = v.invalid_text_count
  }
}
public struct BroadcastMMTExtendedItem: Sendable {
  public let description, value: BroadcastText
}
public struct BroadcastMMTProgramDetails: Sendable {
  public let language: [UInt8]
  public let title, description, extendedDescription: BroadcastText
  public let extendedItems: [BroadcastMMTExtendedItem]
  public let rawDescriptors, fragmentStructure: AcquisitionValue
  private let storage: InformationStorage
  init(_ v: KirinoSIMMTEventDetailsView, _ storage: InformationStorage) {
    self.storage = storage
    language = Array(UnsafeBufferPointer(start: v.language.data, count: v.language.size))
    title = BroadcastText(v.title, storage)
    description = BroadcastText(v.description, storage)
    extendedDescription = BroadcastText(v.extended_description, storage)
    extendedItems = buffer(v.extended_items, v.extended_item_count).map {
      BroadcastMMTExtendedItem(
        description: BroadcastText($0.description, storage),
        value: BroadcastText($0.value, storage))
    }
    rawDescriptors = .init(
      state: InformationState(v.raw_descriptors), reasons: v.raw_descriptors.reasons)
    fragmentStructure = .init(
      state: InformationState(v.fragment_structure), reasons: v.fragment_structure.reasons)
  }
}
public enum BroadcastProgramDetails: Sendable, Equatable {
  case unknown
  case ts(BroadcastTSProgramDetails)
  case mmt(BroadcastMMTProgramDetails)
}
public struct BroadcastProgram: Sendable {
  public let subject: BroadcastSubject
  public let source: BroadcastSignallingSource
  public let association: BroadcastServiceAssociation
  public let eventID: UInt16
  public let actual, following: Bool
  public let startTime, duration: PlaybackTime
  public let runningStatus, tableID, version: UInt8
  public let freeCAMode: Bool
  public let observedOffset: UInt64
  public let genres: [BroadcastGenre]
  public let details: BroadcastProgramDetails
  public let publicationQuality: UInt32
  private let storage: InformationStorage
  init(_ v: KirinoSIEventView, _ storage: InformationStorage) {
    self.storage = storage
    subject = BroadcastSubject(v.subject, storage: storage)
    source = BroadcastSignallingSource(v.source, storage: storage)
    association = BroadcastServiceAssociation(v.association)
    eventID = v.event_id
    actual = v.subject.actual
    following = v.following
    startTime = PlaybackTime(v.start_time)
    duration = PlaybackTime(v.duration)
    runningStatus = v.running_status
    tableID = v.source.table_id
    version = v.version
    freeCAMode = v.free_ca_mode
    observedOffset = v.observed_offset
    genres = buffer(v.genres, v.genre_count).map {
      BroadcastGenre(level1: $0.level1, level2: $0.level2, user1: $0.user1, user2: $0.user2)
    }
    switch v.subject.kind {
    case KIRINO_TRANSPORT_TS: details = .ts(.init(v.details.ts, storage))
    case KIRINO_TRANSPORT_MMT: details = .mmt(.init(v.details.mmt, storage))
    default: details = .unknown
    }
    publicationQuality = v.state.rawValue
  }
}
public struct MMTAssetIdentifierProvenance: Sendable, Equatable {
  public let type: UInt8
  public let scheme: UInt32
}
public enum ServiceComponentDetails: Sendable, Equatable {
  case unknown
  case ts(dataComponentID: UInt16?, captionTiming: UInt8?)
  case mmt(identifier: MMTAssetIdentifierProvenance?)
}
public struct ServiceComponentInformation: Sendable {
  public let id: PlaybackTrackID
  public let transport: TrackTransport
  public let componentTag: UInt16?
  public let details: ServiceComponentDetails
  public let languages: [TrackLanguage]
  public let declaredAudioLayout: TrackAudioMetadata.Layout
  public let mainComponent: Bool?
  public let observedOffset: UInt64?
  private let storage: InformationStorage
  init(_ v: KirinoSIComponentView, _ storage: InformationStorage) {
    self.storage = storage
    id = PlaybackTrackID(v.id)
    transport = TrackTransport(v.transport, storage: storage)
    componentTag = v.has_component_tag ? v.component_tag : nil
    switch v.transport.kind {
    case KIRINO_TRANSPORT_TS:
      let t = v.details.ts
      details = .ts(
        dataComponentID: t.has_data_component_id ? t.data_component_id : nil,
        captionTiming: t.has_caption_timing ? t.caption_timing : nil)
    case KIRINO_TRANSPORT_MMT:
      let t = v.details.mmt
      details = .mmt(
        identifier: t.has_identifier_provenance
          ? .init(type: t.identifier_type, scheme: t.identifier_scheme) : nil)
    default: details = .unknown
    }
    languages = buffer(v.languages, v.language_count).map(TrackLanguage.init)
    declaredAudioLayout = TrackAudioMetadata.Layout(v.declared_audio_layout)
    mainComponent = v.has_main_component ? v.main_component : nil
    observedOffset = v.has_observed_offset ? v.observed_offset : nil
  }
}
public struct BroadcastService: Sendable {
  public let id: PlaybackServiceID?
  public let transport: ServiceTransport?
  public let subject: BroadcastSubject?
  public let source: BroadcastSignallingSource?
  public let association: BroadcastServiceAssociation
  public let components: [ServiceComponentInformation]
  public let actual: Bool
  public let serviceType: UInt8?
  public let provider, name: BroadcastText
  public let eitSchedule, eitPresentFollowing, freeCAMode: Bool?
  public let runningStatus, tableID, version: UInt8?
  public let observedOffset: UInt64?
}
public struct BroadcastProgramAcquisition: Sendable {
  public let subject: BroadcastSubject
  public let source: BroadcastSignallingSource
  public let association: BroadcastServiceAssociation
  public let actual, following, hasPublication: Bool
  public let state: InformationState
  public let version: UInt8
  public let reasons: UInt32
  public let observedOffset: UInt64
  public let eventCount: Int
}
public final class ServiceInformationSnapshot: Sendable {
  public let stamp: InformationStamp
  public let state, programState: InformationState
  public let services: [BroadcastService]
  public let programs: [BroadcastProgram]
  public let acquisitions: [BroadcastProgramAcquisition]
  private let storage: InformationStorage?
  let publishedServices, publishedPrograms: AcquisitionValue
  let minimumCopyBytes: Int
  init(
    stamp: InformationStamp = .init(), state: InformationState = .unobserved,
    programState: InformationState = .unobserved, services: [BroadcastService] = [],
    programs: [BroadcastProgram] = [], acquisitions: [BroadcastProgramAcquisition] = [],
    storage: InformationStorage? = nil, minimumCopyBytes: Int = 0,
    publishedServices: AcquisitionValue? = nil, publishedPrograms: AcquisitionValue? = nil
  ) {
    self.publishedServices =
      publishedServices
      ?? .init(
        state: state,
        reasons: state == .limited ? UInt32(KIRINO_ACQUISITION_REASON_LIMIT) : 0)
    self.publishedPrograms =
      publishedPrograms
      ?? .init(
        state: programState,
        reasons: programState == .limited ? UInt32(KIRINO_ACQUISITION_REASON_LIMIT) : 0)
    self.minimumCopyBytes = minimumCopyBytes
    self.stamp = stamp
    self.state = state
    self.programState = programState
    self.services = services
    self.programs = programs
    self.acquisitions = acquisitions
    self.storage = storage
  }
}
public enum ProgramProjectionState: UInt32, Sendable {
  case unknown, known, ambiguous, stale, absent
}
public struct TSClockWitness: Sendable {
  public let beforePCROffset, afterPCROffset: UInt64
  public let utc, beforePCR, afterPCR: PlaybackTime
  public let tableID: UInt8
  init(_ v: KirinoTSClockAnchorView) {
    beforePCROffset = v.before_pcr_offset
    afterPCROffset = v.after_pcr_offset
    utc = PlaybackTime(v.utc)
    beforePCR = PlaybackTime(v.before_pcr)
    afterPCR = PlaybackTime(v.after_pcr)
    tableID = v.table_id
  }
}
public enum ClockUTCQualification: UInt32, Sendable { case unknown, qualified, conflicting }
public struct MMTClockWitness: Sendable {
  public let source: MMTSourcePoint
  public let flow: MMTNetworkFlow
  public let ntpObservedOffset: UInt64
  public let calendarObservedOffset: UInt64?
  public let era: Int32?
  public let leapIndicator: UInt8
  public let precisionLog2: Int8
  public let qualification: ClockUTCQualification
  public let lowerUTC, upperUTC: PlaybackTime
  init(_ v: KirinoMMTClockAnchorView, _ storage: InformationStorage?) {
    source = MMTSourcePoint(v.source)
    flow = MMTNetworkFlow(v.flow, storage)
    ntpObservedOffset = v.ntp_observed_offset
    calendarObservedOffset = v.has_calendar ? v.calendar_observed_offset : nil
    era = v.has_era ? v.era : nil
    leapIndicator = v.leap_indicator
    precisionLog2 = v.precision_log2
    qualification = ClockUTCQualification(rawValue: v.qualification.rawValue) ?? .unknown
    lowerUTC = PlaybackTime(v.lower_utc)
    upperUTC = PlaybackTime(v.upper_utc)
  }
}
public enum ClockWitnessDetail: Sendable {
  case unknown
  case ts(TSClockWitness)
  case mmt(MMTClockWitness)
}
public struct BroadcastClockWitness: Sendable {
  public let intervalID, observedOffset: UInt64
  public let detail: ClockWitnessDetail
  init(_ v: KirinoClockAnchorView, storage: InformationStorage? = nil) {
    intervalID = v.interval_id
    observedOffset = v.observed_offset
    switch v.kind {
    case KIRINO_TRANSPORT_TS: detail = .ts(TSClockWitness(v.value.ts))
    case KIRINO_TRANSPORT_MMT: detail = .mmt(MMTClockWitness(v.value.mmt, storage))
    default: detail = .unknown
    }
  }
}
public enum ProgramProjectionReason: UInt32, Sendable {
  case none, noEvidence, noClock, noUTC, outsideCoverage, conflict, foreignScope, evicted,
    noProgram, incompleteProgram, limit
}
public struct PresentedProgramInformation: Sendable {
  public let stamp: InformationStamp
  public let identity: PresentationIdentity?
  public let programAcquisition: InformationState
  public let programAcquisitionReasons: UInt32
  public let state: ProgramProjectionState
  public let reason: ProgramProjectionReason
  public let presented: PlaybackTime
  public let utcLower, utcUpper, utcUncertainty, validBegin, validEnd: PlaybackTime
  public let lowerUTCWitness, upperUTCWitness: BroadcastClockWitness?
  public let programObservedOffset: UInt64
  public let sourceOriginProven: Bool
  public let programSource: BroadcastSignallingSource
  public let programSubject: BroadcastSubject
  public let present, following: BroadcastProgram?
  static func unknown(
    _ identity: PresentationIdentity? = nil, stamp: InformationStamp = .init(),
    reason: ProgramProjectionReason = .noEvidence
  ) -> Self {
    Self(
      stamp: stamp, identity: identity,
      programAcquisition: reason == .limit ? .limited : .unobserved,
      programAcquisitionReasons: 0, state: .unknown, reason: reason,
      presented: identity?.pts ?? .invalid, utcLower: .invalid,
      utcUpper: .invalid, utcUncertainty: .invalid, validBegin: .invalid, validEnd: .invalid,
      lowerUTCWitness: nil, upperUTCWitness: nil,
      programObservedOffset: 0, sourceOriginProven: false, programSource: .unknown,
      programSubject: .unknown, present: nil, following: nil)
  }
}
public struct PresentationSnapshot: Sendable {
  public let identity: PresentationIdentity?
  public let position: PlaybackTime?
  public let frozen: Bool
  public let caption: AppliedCaptionSnapshot?
  public let unavailable: FrozenPresentationUnavailable?
  init(
    identity: PresentationIdentity?, frozen: Bool, caption: AppliedCaptionSnapshot?,
    unavailable: FrozenPresentationUnavailable?, position: PlaybackTime? = nil
  ) {
    self.identity = identity
    self.frozen = frozen
    self.caption = caption
    self.unavailable = unavailable
    self.position = position ?? identity?.pts
  }
}
extension PlaybackTime {
  init(_ v: KirinoTime) {
    self.init(value: v.value, timescale: v.timescale, epoch: v.epoch, valid: v.valid)
  }
  var native: KirinoTime {
    KirinoTime(value: value, timescale: timescale, epoch: epoch, valid: valid)
  }
}
func buffer<T>(_ p: UnsafePointer<T>?, _ count: Int) -> UnsafeBufferPointer<T> {
  UnsafeBufferPointer(start: p, count: count)
}
private func language(_ c: (CChar, CChar, CChar, CChar)) -> String {
  String(
    bytes: [UInt8(bitPattern: c.0), UInt8(bitPattern: c.1), UInt8(bitPattern: c.2)],
    encoding: .ascii) ?? ""
}
