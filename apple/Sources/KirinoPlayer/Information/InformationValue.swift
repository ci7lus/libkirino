// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation

public enum InformationInterest: Hashable, Sendable {
  case input, tracks, services, presentedProgram, progress, acquisitionDetails
  case captionContent
  case caption(CaptionOutputID)
}
public struct InformationScope: Sendable, Equatable {
  public let sourceID: PlaybackSourceID?
  public let generation, epoch, acquisitionEpoch: UInt64
}
public enum InformationDelivery: Sendable {
  case baseline(InformationBaseline)
  case changes(InformationChanges)
  public var scope: InformationScope {
    switch self {
    case .baseline(let x): x.scope
    case .changes(let x): x.scope
    }
  }
  public var values: [InformationValue] {
    switch self {
    case .baseline(let x): x.values
    case .changes(let x): x.values
    }
  }
}
public struct InformationBaseline: Sendable {
  public let scope: InformationScope
  public let values: [InformationValue]
}
public struct InformationChanges: Sendable {
  public let scope: InformationScope
  public let values: [InformationValue]
}
public enum InformationValue: Sendable {
  case input(InputInformationValue)
  case tracks(TrackInformationValue)
  case services(ServiceContentValue)
  case presentedProgram(PresentedProgramValue)
  case captionContent(CaptionContentSnapshot)
  case caption(CaptionOutputID, CaptionInformationValue)
  case progress(PlaybackPositionSnapshot)
  case acquisitionDetails(AcquisitionDetailsValue)
  public var interest: InformationInterest {
    switch self {
    case .input: .input
    case .tracks: .tracks
    case .services: .services
    case .presentedProgram: .presentedProgram
    case .captionContent: .captionContent
    case .caption(let output, _): .caption(output)
    case .progress: .progress
    case .acquisitionDetails: .acquisitionDetails
    }
  }
}
public enum InformationObservationFailure: Error, Sendable, Equatable {
  case subscriberLimit, emptyInterests, concurrentIteration, materializationLimit
}
public struct RecordingTimeValue: Sendable, Equatable {
  public let duration: PlaybackTime?
  public let confidence: RecordingTimeInformation.Confidence
  public let basis: RecordingTimeInformation.Basis
  public let reason: RecordingTimeInformation.Reason
  public let mediaTimelineDiscontinuous, originObserved, completeInput: Bool
  init(_ value: RecordingTimeInformation) {
    duration = value.duration
    confidence = value.confidence
    basis = value.basis
    reason = value.reason
    mediaTimelineDiscontinuous = value.mediaTimelineDiscontinuous
    originObserved = value.originObserved
    completeInput = value.completeInput
  }
}
public struct RecordingStartValue: Sendable, Equatable {
  public let estimatedDate, lowerBound, upperBound: Date?
  public let state: RecordingStartInformation.State
  public let precision: RecordingStartInformation.Precision
  public let reason: RecordingStartInformation.Reason
  public let reliability: RecordingStartInformation.Reliability
  public let headCoverage: Bool
  public let anchorResolution: PlaybackTime?
  init(_ value: RecordingStartInformation) {
    estimatedDate = value.estimatedDate
    lowerBound = value.lowerBound
    upperBound = value.upperBound
    state = value.state
    precision = value.precision
    reason = value.reason
    reliability = value.reliability
    headCoverage = value.headCoverage
    anchorResolution = value.anchorResolution
  }
}
public struct InputInformationValue: Sendable, Equatable {
  public let state: InformationState
  public let format: InputFormatInformation?
  public let finite, reopenable: Bool?
  public let byteLength: UInt64?
  public let byteSeek, timeSeek: CapabilityAvailability?
  public let identityEvidence: InputIdentityEvidence?
  public let recordingTime: RecordingTimeValue?
  public let recordingStart: RecordingStartValue
  public let serviceSelection: AcquisitionValue
  public let selectedService: PlaybackServiceID?
}
public struct TrackSelectionValue: Sendable, Equatable {
  public let requested: TrackSelection
  public let dualMono: DualMonoSelection?
  public let appliedTrack: PlaybackTrackID?
  public let availability: SelectionAvailability
  public let reason: SelectionReason?
  init(_ value: SelectionSnapshot) {
    requested = value.requested
    dualMono = value.dualMono
    appliedTrack = value.appliedTrack
    availability = value.availability
    reason = value.reason
  }
}
public struct TrackInformationValue: Sendable, Equatable {
  public let state: InformationState
  public let tracks: [TrackContent]
  public let audioSelection, videoSelection: TrackSelectionValue
  private let storage: InformationStorage?
  init(
    state: InformationState, tracks: [TrackContent], audioSelection: TrackSelectionValue,
    videoSelection: TrackSelectionValue, storage: InformationStorage? = nil
  ) {
    self.state = state
    self.tracks = tracks
    self.audioSelection = audioSelection
    self.videoSelection = videoSelection
    self.storage = storage
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.state == rhs.state && lhs.tracks == rhs.tracks
      && lhs.audioSelection == rhs.audioSelection && lhs.videoSelection == rhs.videoSelection
  }
}
public struct ServiceContentValue: Sendable, Equatable {
  public let state, programState: InformationState
  public let stateReasons, programStateReasons: UInt32
  public let services: [BroadcastServiceContent]
  public let programs: [BroadcastProgramContent]
  private let owner: ServiceInformationSnapshot
  init(_ value: ServiceInformationSnapshot, sharing old: Self? = nil) {
    owner = value
    state = value.publishedServices.state
    stateReasons = value.publishedServices.reasons
    programState = value.publishedPrograms.state
    programStateReasons = value.publishedPrograms.reasons
    if let old, old.owner.stamp.observation == value.stamp.observation,
      old.owner.stamp.contentRevision == value.stamp.contentRevision,
      old.owner.state != .limited, old.owner.programState != .limited,
      value.state != .limited, value.programState != .limited
    {
      services = old.services
      programs = old.programs
    } else {
      services = value.services.map(BroadcastServiceContent.init)
      programs = value.programs.map(BroadcastProgramContent.init)
    }
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.state == rhs.state && lhs.programState == rhs.programState
      && lhs.stateReasons == rhs.stateReasons && lhs.programStateReasons == rhs.programStateReasons
      && lhs.services == rhs.services && lhs.programs == rhs.programs
  }
}
public struct InformationProvenance: Sendable, Equatable {
  public let scope: PresentationScope
  public let nativeEpoch: UInt64
  public let trackID: PlaybackTrackID
  init(_ value: PresentationIdentity) {
    scope = value.scope
    nativeEpoch = value.nativeEpoch
    trackID = value.trackID
  }
}
public struct PresentedProgramValue: Sendable, Equatable {
  public let provenance: InformationProvenance?
  public let frozen: Bool
  public let state: ProgramProjectionState
  public let reason: ProgramProjectionReason
  public let programAcquisition: InformationState
  public let programAcquisitionReasons: UInt32
  public let sourceOriginProven: Bool
  public let programSource: BroadcastSignallingSource
  public let programSubject: BroadcastSubject
  public let utcLowerOffset, utcUpperOffset: PlaybackTime?
  public let validBegin, validEnd: PlaybackTime
  public let present, following: BroadcastProgramContent?
}
public struct CaptionPlaneValue: Sendable, Equatable {
  public let state: CaptionDisplayState
  public let visible: Bool
  public let text: String?
  public let textComplete: Bool
  public let start, end: PlaybackTime
  public let component: PlaybackTrackID?
  public let languageTag: UInt8?
  public let language: String?
  public let failure: CaptionFailure?
  public let image: CaptionImage?
  init(_ value: AppliedCaptionPlane) {
    state = value.state
    visible = value.visible
    text = value.text
    textComplete = value.textComplete
    start = value.start
    end = value.end
    component = value.component
    languageTag = value.languageTag
    language = value.language
    failure = value.failure
    image = value.image
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.state == rhs.state && lhs.visible == rhs.visible && lhs.text == rhs.text
      && lhs.textComplete == rhs.textComplete && lhs.start == rhs.start && lhs.end == rhs.end
      && lhs.component == rhs.component && lhs.languageTag == rhs.languageTag
      && lhs.language == rhs.language && lhs.failure == rhs.failure
      && SemanticInformation.sameImage(lhs.image, rhs.image)
  }
}
public struct CaptionInformationValue: Sendable, Equatable {
  public var activity: PlaybackOutputActivity = .active
  public var routeRevision: UInt64 = 0
  public let output: CaptionOutputID
  public let provenance: InformationProvenance?
  public let frozen: Bool
  public let caption, superimpose: CaptionPlaneValue
  public let image: CaptionImage?
  public let target: CaptionTarget?
  let geometry: ResolvedCaptionGeometry?
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.activity == rhs.activity && lhs.routeRevision == rhs.routeRevision
      && lhs.output == rhs.output && lhs.provenance == rhs.provenance && lhs.frozen == rhs.frozen
      && lhs.caption == rhs.caption && lhs.superimpose == rhs.superimpose
      && lhs.geometry == rhs.geometry && SemanticInformation.sameImage(lhs.image, rhs.image)
  }
}
public struct AcquisitionValue: Sendable, Equatable {
  public let state: InformationState
  public let reasons: UInt32
}
public struct AcquisitionDetailsValue: Sendable, Equatable {
  public let inventory, components, services, events, clock, clockMapping: AcquisitionValue
  public let finished: Bool
  public let terminalCode: Int32
}
