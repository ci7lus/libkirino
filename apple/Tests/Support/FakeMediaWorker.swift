// SPDX-License-Identifier: MPL-2.0
import Foundation

@testable import KirinoPlayer

final class FakeMediaWorker: MediaWorking, @unchecked Sendable {
  let events = WorkerEvents()
  private let kinds: [PlaybackTrack.Kind]
  private let finite: Bool
  private let seekable: Bool
  private let lock = NSLock()
  private var cancelled = false
  private var preparedCatalog: PlaybackCatalog?
  private var selection: AudioSelectionCommand?
  var automaticallyAcknowledgeSelection = true
  var latestAudioSelection: AudioSelectionCommand? { lock.withLock { selection } }
  private(set) var startedGeneration: UInt64 = 0
  var onStart: (@Sendable () -> Void)?
  var onMediaAccepted: (@Sendable () -> Void)?
  private let firstMedia: OwnedMedia?
  private let onJoin: (@Sendable () async -> Void)?
  private let startFailure: PlaybackFailure?

  init(
    kinds: [PlaybackTrack.Kind] = [.video, .audio], finite: Bool = true, seekable: Bool = true,
    firstMedia: OwnedMedia? = nil, onJoin: (@Sendable () async -> Void)? = nil,
    startFailure: PlaybackFailure? = nil
  ) {
    self.firstMedia = firstMedia
    self.onJoin = onJoin
    self.startFailure = startFailure
    self.kinds = kinds
    self.finite = finite
    self.seekable = seekable
  }

  func start(
    source: PreparedSource, purpose: OpenPurpose, serviceID: UInt16?, generation: UInt64,
    seekTo: PlaybackTime? = nil
  ) {
    startedGeneration = generation
    onStart?()
    let capabilities = InputCapabilitySnapshot(
      sourceID: source.sourceID, revision: 1, finite: finite,
      reopenable: true, byteLength: finite ? 100000 : nil,
      byteSeek: seekable ? .available : .unavailable,
      timeSeek: seekable ? .available : .unavailable,
      knownTimeRange: nil,
      identityEvidence: InputIdentityEvidence(confidence: .uncertain, basis: .none),
      evidence: .unobserved)
    let catalog = PlaybackCatalog(
      serviceID: .fixture(1),
      tracks: kinds.enumerated().map {
        PlaybackTrack(id: .fixture($0.offset + 100), kind: $0.element, codec: .unknown)
      }, capabilities: capabilities)
    lock.withLock { preparedCatalog = catalog }
    DispatchQueue.global().async { [self] in
      if let startFailure {
        _ = events.send(.failed(startFailure, generation: generation))
      } else if let serviceID, serviceID != 1 {
        _ = events.send(.failed(.unavailableService, generation: generation))
      } else {
        if events.send(.catalog(catalog, generation: generation)), let firstMedia {
          if events.send(.media(firstMedia, generation: generation)) {
            onMediaAccepted?()
          }
        }
      }
    }
  }
  func cancel() {
    lock.withLock { cancelled = true }
    events.cancel()
  }
  func join() async { await onJoin?() }
  func selectAudio(_ command: AudioSelectionCommand) {
    let catalog = lock.withLock {
      selection = command
      return preparedCatalog
    }
    guard let catalog, automaticallyAcknowledgeSelection || command.requestRevision == 0 else {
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
      reason = why
    }
    let result = AudioSelectionResult(
      sourceID: command.sourceID,
      requestRevision: command.requestRevision, appliedRevision: command.requestRevision,
      outputRevision: command.requestRevision, appliedTrack: track, availability: state,
      reason: reason)
    DispatchQueue.global().async { [self] in
      _ = events.selections.send(.audioSelection(result, generation: startedGeneration))
    }
  }
}
