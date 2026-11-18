import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

@testable import KirinoPlayer

extension ResolvedTrackTarget.UnavailableReason {
  fileprivate var selectionReason: SelectionReason {
    switch self {
    case .trackMissing: .trackMissing
    case .missingIdentity: .missingIdentity
    case .ambiguousIdentity: .ambiguousIdentity
    case .serviceChanged: .serviceChanged
    }
  }
}

final class FakeMediaWorker: MediaWorking, @unchecked Sendable {
  #if DEBUG
    let diagnosticMailbox = DiagnosticMailbox<WorkerDiagnosticSnapshot?>(nil)
    var diagnosticSnapshot: WorkerDiagnosticSnapshot? { diagnosticMailbox.load() }
  #endif
  let events = WorkerEvents()
  let information: InformationMailbox? = InformationMailbox()
  private let kinds: [PlaybackTrack.Kind]
  private let finite: Bool
  private let sourceScopedIdentities: Bool
  private let seekable: Bool
  private let lock = NSCondition()
  private var initialAudioAcknowledged = false, initialVideoAcknowledged = false
  private var cancelled = false
  private var informationRequests = 0
  var requestedInformationCount: Int { lock.withLock { informationRequests } }
  func requestInformation() { lock.withLock { informationRequests += 1 } }
  private var preparedCatalog: PlaybackCatalog?
  private var selection: AudioSelectionCommand?
  private var videoSelection: VideoSelectionCommand?
  var latestVideoSelection: VideoSelectionCommand? { lock.withLock { videoSelection } }
  var automaticallyAcknowledgeSelection = true
  var automaticallyAcknowledgeInitialSelection = true
  var latestAudioSelection: AudioSelectionCommand? { lock.withLock { selection } }
  private(set) var startedGeneration: UInt64 = 0
  private(set) var startedSeek: RecordingSeekTarget?
  var onStart: (@Sendable () -> Void)?
  var onMediaAccepted: (@Sendable () -> Void)?
  private let firstMedia: OwnedMedia?
  private let onJoin: (@Sendable () async -> Void)?
  private let startDelay: TimeInterval
  private let startFailure: PlaybackFailure?

  init(
    kinds: [PlaybackTrack.Kind] = [.video, .audio], finite: Bool = true, seekable: Bool = true,
    firstMedia: OwnedMedia? = nil, onJoin: (@Sendable () async -> Void)? = nil,
    startFailure: PlaybackFailure? = nil, sourceScopedIdentities: Bool = false,
    startDelay: TimeInterval = 0
  ) {
    self.startDelay = startDelay
    self.sourceScopedIdentities = sourceScopedIdentities
    self.firstMedia = firstMedia
    self.onJoin = onJoin
    self.startFailure = startFailure
    self.kinds = kinds
    self.finite = finite
    self.seekable = seekable
  }

  func configureCaptionBudget(_ budget: CaptionBudget?) {}
  func configureVideoOutput(minimumHeight: Int?, budget: VideoImageBudget?) {}
  func start(
    source: PreparedSource, purpose: OpenPurpose, service: PlaybackServiceSelector,
    generation: UInt64,
    seek: RecordingSeekTarget? = nil
  ) {
    startedGeneration = generation
    startedSeek = seek
    onStart?()
    var nativeTime = KirinoRecordingTimeInfo()
    nativeTime.source.value = source.sourceID.value
    nativeTime.observed_start = KirinoTime(value: 0, timescale: 1, epoch: 0, valid: true)
    nativeTime.origin_observed = true
    let capabilities = InputCapabilitySnapshot(
      sourceID: source.sourceID, revision: 1, finite: finite,
      reopenable: true, byteLength: finite ? 100000 : nil,
      byteSeek: seekable ? .available : .unavailable,
      timeSeek: seekable ? .available : .unavailable,
      knownTimeRange: nil,
      identityEvidence: InputIdentityEvidence(confidence: .uncertain, basis: .none),
      evidence: .unobserved, recordingTime: RecordingTimeInformation(nativeTime))
    let catalog = PlaybackCatalog(
      serviceID: sourceScopedIdentities
        ? PlaybackServiceID(sourceID: source.sourceID, value: (1 << 32) + 1) : .fixture(1),
      tracks: kinds.enumerated().map {
        PlaybackTrack(
          id: sourceScopedIdentities
            ? PlaybackTrackID(
              sourceID: source.sourceID, value: UInt64($0.offset + 100) + (1 << 32))
            : .fixture($0.offset + 100), kind: $0.element, codec: .unknown)
      }, capabilities: capabilities, tsServiceID: 1)
    lock.withLock { preparedCatalog = catalog }
    let unavailable =
      switch service {
      case .automatic: false
      case .ts(let id): id != 1
      case .canonical(let id): id != catalog.serviceID
      }
    DispatchQueue.global().asyncAfter(deadline: .now() + startDelay) { [self] in
      if let startFailure {
        _ = events.send(.failed(startFailure, generation: generation))
      } else if unavailable {
        _ = events.send(.failed(.unavailableService, generation: generation))
      } else {
        if events.send(.catalog(catalog, generation: generation)), let firstMedia {
          lock.lock()
          while !cancelled && (!initialAudioAcknowledged || !initialVideoAcknowledged) {
            lock.wait()
          }
          let stopped = cancelled
          lock.unlock()
          if !stopped, seek != nil, firstMedia.kind == (kinds.contains(.video) ? .video : .audio) {
            let stamp =
              firstMedia.sourceStamp
              ?? MediaSourceStamp(
                KirinoSourcePosition(),
                workerGeneration: generation, nativeEpoch: firstMedia.nativeEpoch, trackRevision: 0,
                pts: PlaybackTime(
                  CMSampleBufferGetPresentationTimeStamp(firstMedia.sample),
                  epoch: firstMedia.nativeEpoch),
                duration: PlaybackTime(
                  CMSampleBufferGetDuration(firstMedia.sample), epoch: firstMedia.nativeEpoch))
            _ = events.send(.seekPrepared(.sample(stamp), generation: generation))
          }
          if !stopped && events.send(.media(firstMedia, generation: generation)) {
            onMediaAccepted?()
          }
        }
      }
    }
  }
  func cancel() {
    lock.withLock {
      cancelled = true
      lock.broadcast()
    }
    events.cancel()
  }
  func join() async { await onJoin?() }
  func selectAudio(_ command: AudioSelectionCommand) {
    let catalog = lock.withLock {
      selection = command
      return preparedCatalog
    }
    guard let catalog,
      command.requestRevision == 0
        ? automaticallyAcknowledgeInitialSelection : automaticallyAcknowledgeSelection
    else {
      return
    }
    let track: PlaybackTrackID?
    let state: SelectionAvailability
    let reason: SelectionReason?
    switch command.target {
    case .automatic:
      track = catalog.tracks.first { $0.kind == .audio }?.id
      state = track == nil ? .unavailable : .available
      reason = track == nil ? .trackMissing : nil
    case .specified(let id):
      track = id
      state = .available
      reason = nil
    case .disabled:
      track = nil
      state = .disabled
      reason = nil
    case .unavailable(let why):
      track = nil
      state = .unavailable
      reason = why.selectionReason
    }
    let result = TrackSelectionResult(
      sourceID: command.sourceID,
      requestRevision: command.requestRevision, appliedRevision: command.requestRevision,
      outputRevision: command.requestRevision, appliedTrack: track, availability: state,
      reason: reason)
    DispatchQueue.global().async { [self] in
      _ = events.selections.send(.audioSelection(result, generation: startedGeneration))
      lock.withLock {
        initialAudioAcknowledged = true
        lock.broadcast()
      }
    }
  }
  func selectVideo(_ command: VideoSelectionCommand) {
    let catalog = lock.withLock {
      videoSelection = command
      return preparedCatalog
    }
    guard let catalog,
      command.requestRevision == 0
        ? automaticallyAcknowledgeInitialSelection : automaticallyAcknowledgeSelection
    else {
      return
    }
    let track: PlaybackTrackID?
    let state: SelectionAvailability
    let reason: SelectionReason?
    switch command.target {
    case .automatic:
      track = catalog.tracks.first { $0.kind == .video }?.id
      state = track == nil ? .unavailable : .available
      reason = track == nil ? .trackMissing : nil
    case .specified(let id):
      track = id
      state = .available
      reason = nil
    case .disabled:
      track = nil
      state = .disabled
      reason = nil
    case .unavailable(let why):
      track = nil
      state = .unavailable
      reason = why.selectionReason
    }
    let result = TrackSelectionResult(
      sourceID: command.sourceID,
      requestRevision: command.requestRevision, appliedRevision: command.requestRevision,
      outputRevision: command.requestRevision, appliedTrack: track, availability: state,
      reason: reason)
    DispatchQueue.global().async { [self] in
      _ = events.selections.send(.videoSelection(result, generation: startedGeneration))
      lock.withLock {
        initialVideoAcknowledged = true
        lock.broadcast()
      }
    }
  }
}
