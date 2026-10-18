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
      serviceID: 1,
      tracks: kinds.enumerated().map {
        PlaybackTrack(id: Int32($0.offset + 100), kind: $0.element, codec: .unknown)
      }, capabilities: capabilities)
    DispatchQueue.global().async { [self] in
      if let startFailure {
        _ = events.send(.failed(startFailure, generation: generation))
      } else if let serviceID, serviceID != catalog.serviceID {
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
  func selectAudio(_ command: AudioSelectionCommand) {}
}
