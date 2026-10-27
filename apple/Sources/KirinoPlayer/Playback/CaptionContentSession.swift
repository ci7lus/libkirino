// SPDX-License-Identifier: MPL-2.0
import Foundation

/// PlaybackSession owns serialization and clock sampling; this state never touches an output actor.
struct CaptionContentSession {
  private var previous: CaptionContentSnapshot?
  private var revision: UInt64 = 0
  mutating func reset() { previous = nil }
  mutating func snapshot(
    provenance: CaptionContentProvenance?, clock: CaptionContentClock,
    position: PlaybackTime, caption: CaptionContentPlane,
    superimpose: CaptionContentPlane, frozen: Bool = false
  ) -> CaptionContentSnapshot {
    let candidate = CaptionContentSnapshot(
      provenance: provenance, clock: clock,
      position: position, revision: revision, caption: caption, superimpose: superimpose,
      frozen: frozen)
    if previous != candidate { revision &+= 1 }
    let result = CaptionContentSnapshot(
      provenance: provenance, clock: clock,
      position: position, revision: revision, caption: caption, superimpose: superimpose,
      frozen: frozen)
    previous = result
    return result
  }
  static func clock(_ state: PlaybackState, anchored: Bool) -> CaptionContentClock {
    switch state {
    case .idle: .unobserved
    case .preparing, .ready: .pending
    case .playing: anchored ? .running : .pending
    case .paused: .paused
    case .buffering: .buffering
    case .ended: .ended
    case .failed: .failed
    }
  }
}

/// Internal bounded native timeline owner survives live worker retirement. Public snapshots
/// still own only copied metadata leases. Acquisition provenance stays at capture time;
/// observation delivery uses the session's current post-retirement scope.
struct FrozenCaptionContent: Sendable {
  let timeline: CaptionTimeline?
  let catalog: PlaybackCatalog?
  let provenance: CaptionContentProvenance?
  let position: PlaybackTime
  private let selectableTimeline: Bool
  let fallback: CaptionContentProjector.Planes
  init(timeline: CaptionTimeline?, catalog: PlaybackCatalog?, snapshot: CaptionContentSnapshot) {
    self.timeline = timeline
    self.catalog = catalog
    provenance = snapshot.provenance
    position = snapshot.position
    selectableTimeline =
      timeline != nil && catalog != nil && snapshot.position.valid && snapshot.clock != .pending
    if selectableTimeline {
      fallback = .init(caption: .init(state: .pending), superimpose: .init(state: .pending))
    } else {
      fallback = .init(caption: snapshot.caption, superimpose: snapshot.superimpose)
    }
  }
  func planes(
    projector: CaptionContentProjector, settings: [CaptionPlane: CaptionSettings],
    revisions: [CaptionPlane: UInt64]
  ) -> CaptionContentProjector.Planes {
    guard selectableTimeline, let catalog else {
      // No retained selectable timeline: reflect changed selection as pending.
      func pending(_ plane: CaptionPlane, _ old: CaptionContentPlane) -> CaptionContentPlane {
        guard (revisions[plane] ?? 0) != old.selectionRevision else { return old }
        let config = settings[plane] ?? .init()
        let tag: UInt8? = if case .tag(let tag) = config.language { tag } else { nil }
        return .init(
          state: .pending,
          component: catalog.flatMap { config.selectedComponent(in: $0.tracks, plane: plane) },
          languageTag: tag, selectionRevision: revisions[plane] ?? 0)
      }
      return .init(
        caption: pending(.caption, fallback.caption),
        superimpose: pending(.superimpose, fallback.superimpose))
    }
    return projector.select(
      timeline: timeline, catalog: catalog, at: position,
      settings: settings, revisions: revisions, expectedNativeEpoch: provenance?.nativeEpoch)
  }
  func observationRevision(
    settings: [CaptionPlane: CaptionSettings], revisions: [CaptionPlane: UInt64]
  ) -> UInt64 {
    CaptionContentProjector.observationRevision(
      timeline: timeline, catalog: catalog, at: position,
      settings: settings, revisions: revisions, expectedNativeEpoch: provenance?.nativeEpoch)
  }
}
