// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum TrackSelection: Sendable, Equatable {
  case automatic
  case specified(PlaybackTrackID)
  case disabled
}
public enum SelectionAvailability: Sendable, Equatable {
  case pending, available, unavailable, disabled
}
public enum SelectionFailureStatus: Sendable, Equatable {
  case unsupported, invalidData, ioError, resourceLimit, outOfMemory, cancelled, sourceChanged
  case unknown(UInt32)

  init(_ status: KirinoStatus) {
    self =
      switch status {
      case KIRINO_UNSUPPORTED: .unsupported
      case KIRINO_INVALID_DATA: .invalidData
      case KIRINO_IO_ERROR: .ioError
      case KIRINO_LIMIT: .resourceLimit
      case KIRINO_NO_MEMORY: .outOfMemory
      case KIRINO_CANCELLED: .cancelled
      case KIRINO_SOURCE_CHANGED: .sourceChanged
      default: .unknown(status.rawValue)
      }
  }
}
public enum SelectionReason: Sendable, Equatable {
  case trackMissing, unsupported, missingIdentity, ambiguousIdentity, serviceChanged,
    alignmentLimit
  case awaitingConfiguration, configurationUnavailable
  case decoderFailure(SelectionFailureStatus, reason: PlaybackDecoderReason, nativeCode: Int32)
  case commandRejected(SelectionFailureStatus)
}
public struct SelectionSnapshot: Sendable, Equatable {
  public let requested: TrackSelection
  public let dualMono: DualMonoSelection?
  public let requestedRevision: UInt64
  public let appliedRevision: UInt64
  public let appliedTrack: PlaybackTrackID?
  public let availability: SelectionAvailability
  public let reason: SelectionReason?
  static let initialVideo = SelectionSnapshot(
    requested: .automatic, dualMono: nil,
    requestedRevision: 0, appliedRevision: 0, appliedTrack: nil, availability: .pending,
    reason: nil)
  static let initial = SelectionSnapshot(
    requested: .automatic, dualMono: .default, requestedRevision: 0, appliedRevision: 0,
    appliedTrack: nil, availability: .pending, reason: nil)
}

enum ResolvedTrackTarget: Sendable, Equatable {
  enum UnavailableReason: Sendable, Equatable {
    case trackMissing, missingIdentity, ambiguousIdentity, serviceChanged
  }
  case automatic
  case specified(PlaybackTrackID)
  case disabled
  case unavailable(UnavailableReason)
}
struct AudioSelectionCommand: Sendable, Equatable {
  let sourceID: PlaybackSourceID
  let requestRevision: UInt64
  let target: ResolvedTrackTarget
  let dualMono: DualMonoSelection
  let position: PlaybackTime
  var output: AudioOutputMode = .direct
}
struct TrackSelectionResult: Sendable, Equatable {
  let sourceID: PlaybackSourceID
  let requestRevision: UInt64
  let appliedRevision: UInt64
  let outputRevision: UInt64
  let appliedTrack: PlaybackTrackID?
  let availability: SelectionAvailability
  let reason: SelectionReason?
}
struct TrackSelectionIntent: Sendable {
  private struct Reference: Sendable {
    let sourceID: PlaybackSourceID
    let tag: UInt16?
    let ts: TSTrackInformation?
  }
  let kind: PlaybackTrack.Kind
  let requested: TrackSelection
  let dualMono: DualMonoSelection
  let output: AudioOutputMode
  let revision: UInt64
  private let reference: Reference?
  static let automatic = TrackSelectionIntent()
  static let automaticVideo = TrackSelectionIntent(kind: .video)
  private init(kind: PlaybackTrack.Kind = .audio) {
    self.kind = kind
    requested = .automatic
    dualMono = .default
    output = .direct
    revision = 0
    reference = nil
  }
  init(
    requested: TrackSelection, dualMono: DualMonoSelection, revision: UInt64,
    catalog: PlaybackCatalog, kind: PlaybackTrack.Kind = .audio,
    output: AudioOutputMode = .direct
  ) throws {
    self.kind = kind
    self.requested = requested
    self.dualMono = dualMono
    self.output = output
    self.revision = revision
    if case .specified(let id) = requested {
      guard let track = catalog.tracks.first(where: { $0.id == id && $0.kind == kind })
      else {
        throw PlaybackFailure.invalidValue
      }
      reference = Reference(
        sourceID: catalog.sourceID, tag: track.componentTag, ts: track.transport.tsInformation)
    } else {
      reference = nil
    }
  }
  func resolve(
    in catalog: PlaybackCatalog, position: PlaybackTime, route: AudioRouteSnapshot? = nil
  ) -> AudioSelectionCommand {
    let target: ResolvedTrackTarget
    switch requested {
    case .automatic: target = .automatic
    case .disabled: target = .disabled
    case .specified(let original):
      if reference?.sourceID == catalog.sourceID {
        target =
          catalog.tracks.contains { $0.id == original && $0.kind == kind }
          ? .specified(original) : .unavailable(.trackMissing)
      } else if let reference, let ts = reference.ts {
        let serviceTracks = catalog.tracks.filter {
          guard $0.kind == kind, let candidate = $0.transport.tsInformation else { return false }
          return candidate.transportStreamID == ts.transportStreamID
            && candidate.serviceID == ts.serviceID
            && (ts.originalNetworkID == nil
              || candidate.originalNetworkID == ts.originalNetworkID)
        }
        if serviceTracks.isEmpty {
          target = .unavailable(.serviceChanged)
        } else if let tag = reference.tag {
          let matches = serviceTracks.filter { $0.componentTag == tag }
          target =
            matches.count == 1
            ? .specified(matches[0].id)
            : .unavailable(matches.isEmpty ? .trackMissing : .ambiguousIdentity)
        } else {
          target = .unavailable(.missingIdentity)
        }
      } else {
        target = .unavailable(.missingIdentity)
      }
    }
    return AudioSelectionCommand(
      sourceID: catalog.sourceID, requestRevision: revision,
      target: target, dualMono: dualMono, position: position, output: output.resolved(on: route))
  }
}

extension AudioSelectionCommand {
  var native: KirinoAudioSelectionCommand {
    var command = KirinoAudioSelectionCommand()
    command.source = KirinoSourceID(value: sourceID.value)
    command.revision = requestRevision
    command.position = KirinoTime(
      value: position.value, timescale: position.timescale,
      epoch: position.epoch, valid: position.valid)
    switch dualMono {
    case .default: command.dual_mono = KIRINO_AAC_DEFAULT
    case .main: command.dual_mono = KIRINO_AAC_MAIN
    case .sub: command.dual_mono = KIRINO_AAC_SUB
    }
    switch output {
    case .direct, .matchingRoute: command.output = KIRINO_APPLE_AUDIO_DIRECT
    case .surround51: command.output = KIRINO_APPLE_AUDIO_SURROUND
    case .stereo: command.output = KIRINO_APPLE_AUDIO_STEREO
    }
    switch target {
    case .automatic: command.mode = KIRINO_SELECT_AUTOMATIC
    case .specified(let id):
      command.mode = KIRINO_SELECT_SPECIFIED
      command.track = id.native
    case .disabled: command.mode = KIRINO_SELECT_DISABLED
    case .unavailable(let reason):
      command.mode = KIRINO_SELECT_UNAVAILABLE
      switch reason {
      case .trackMissing: command.unavailable_reason = KIRINO_SELECTION_TRACK_MISSING
      case .missingIdentity: command.unavailable_reason = KIRINO_SELECTION_MISSING_IDENTITY
      case .ambiguousIdentity:
        command.unavailable_reason = KIRINO_SELECTION_AMBIGUOUS_IDENTITY
      case .serviceChanged: command.unavailable_reason = KIRINO_SELECTION_SERVICE_CHANGED
      }
    }
    return command
  }
}
extension TrackSelectionResult {
  init(_ value: KirinoSelectionResult) {
    sourceID = PlaybackSourceID(value: value.source.value)
    requestRevision = value.requested_revision
    appliedRevision = value.applied_revision
    outputRevision = value.media_revision
    appliedTrack = value.applied_track.value == 0 ? nil : PlaybackTrackID(value.applied_track)
    switch value.state {
    case KIRINO_SELECTION_AVAILABLE: availability = .available
    case KIRINO_SELECTION_DISABLED: availability = .disabled
    case KIRINO_SELECTION_PENDING: availability = .pending
    default: availability = .unavailable
    }
    switch value.reason {
    case KIRINO_SELECTION_TRACK_MISSING: reason = .trackMissing
    case KIRINO_SELECTION_UNSUPPORTED: reason = .unsupported
    case KIRINO_SELECTION_MISSING_IDENTITY: reason = .missingIdentity
    case KIRINO_SELECTION_AMBIGUOUS_IDENTITY: reason = .ambiguousIdentity
    case KIRINO_SELECTION_SERVICE_CHANGED: reason = .serviceChanged
    case KIRINO_SELECTION_ALIGNMENT_LIMIT: reason = .alignmentLimit
    case KIRINO_SELECTION_DECODER_CONFIGURATION:
      reason = availability == .pending ? .awaitingConfiguration : .configurationUnavailable
    case KIRINO_SELECTION_DECODER_FAILURE:
      reason = .decoderFailure(
        SelectionFailureStatus(value.decoder_status),
        reason: PlaybackDecoderReason(native: value.decoder_failure.reason),
        nativeCode: value.decoder_failure.native_code)
    default: reason = nil
    }
  }
}

struct VideoSelectionCommand: Sendable, Equatable {
  let sourceID: PlaybackSourceID
  let requestRevision: UInt64
  let target: ResolvedTrackTarget
  let position: PlaybackTime
  init(_ command: AudioSelectionCommand) {
    sourceID = command.sourceID
    requestRevision = command.requestRevision
    target = command.target
    position = command.position
  }
  var native: KirinoVideoSelectionCommand {
    let common = AudioSelectionCommand(
      sourceID: sourceID, requestRevision: requestRevision,
      target: target, dualMono: .default, position: position
    ).native
    return KirinoVideoSelectionCommand(
      mode: common.mode, source: common.source,
      track: common.track, revision: common.revision, position: common.position,
      unavailable_reason: common.unavailable_reason)
  }
}
