// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum CaptionContentState: Sendable, Equatable {
  case unobserved, pending, absent, available, failed
}
public enum CaptionContentFailure: Sendable, Equatable {
  case limit, unsupported
  case selectionFailed(code: Int32)
  case decodeFailed(code: Int32)
}
public enum CaptionContentTimeBasis: Sendable, Equatable {
  case pes, observation, broadcast
  init(_ value: KirinoCaptionTimeBasis) {
    switch value {
    case KIRINO_CAPTION_TIME_OBSERVATION: self = .observation
    case KIRINO_CAPTION_TIME_BROADCAST: self = .broadcast
    default: self = .pes
    }
  }
}
public enum CaptionContentClock: Sendable, Equatable {
  case unobserved, pending, running, paused, buffering, ended, failed
}
public struct CaptionContentProvenance: Sendable, Equatable {
  public let sourceID: PlaybackSourceID
  public let observation: AcquisitionIdentity
  public let generation, epoch: UInt64
  public let nativeEpoch: UInt64?
}
public struct CaptionContentPlane: Sendable, Equatable {
  public let state: CaptionContentState
  public let text: String?
  public let textComplete: Bool
  public let component: PlaybackTrackID?
  public let languageTag: UInt8?
  public let language: String?
  public let start, end, startLower, startUpper: PlaybackTime
  public let timeBasis: CaptionContentTimeBasis?
  public let documentSerial, managementRevision, selectionRevision, nativeEpoch: UInt64
  public let failure: CaptionContentFailure?
  // Only the owned text allocation's lease survives conversion; no native document or image.
  private let storage: CaptionContentStorage?
  init(
    state: CaptionContentState, component: PlaybackTrackID? = nil,
    languageTag: UInt8? = nil, selectionRevision: UInt64 = 0,
    failure: CaptionContentFailure? = nil
  ) {
    self.state = state
    self.component = component
    self.languageTag = languageTag
    self.selectionRevision = selectionRevision
    self.failure = failure
    text = nil
    textComplete = false
    language = nil
    start = .invalid
    end = .invalid
    startLower = .invalid
    startUpper = .invalid
    timeBasis = nil
    documentSerial = 0
    managementRevision = 0
    nativeEpoch = 0
    storage = nil
  }
  init(_ view: KirinoCaptionSnapshotView, storage: CaptionContentStorage?) {
    switch view.state {
    case KIRINO_CAPTION_AVAILABLE: state = .available
    case KIRINO_CAPTION_ABSENT: state = .absent
    case KIRINO_CAPTION_PENDING: state = .pending
    default: state = .unobserved
    }
    component = PlaybackTrackID(view.component)
    languageTag = view.language_tag
    language =
      view.language == 0
      ? nil
      : String(
        bytes: [
          UInt8((view.language >> 16) & 255),
          UInt8((view.language >> 8) & 255), UInt8(view.language & 255),
        ], encoding: .ascii)
    text =
      state == .available
      ? view.text.map {
        String(
          decoding: UnsafeBufferPointer(
            start: UnsafeRawPointer($0).assumingMemoryBound(to: UInt8.self),
            count: view.text_size), as: UTF8.self)
      } ?? "" : nil
    textComplete = view.text_complete
    start = PlaybackTime(view.start)
    end = PlaybackTime(view.end)
    startLower = PlaybackTime(view.start_lower)
    startUpper = PlaybackTime(view.start_upper)
    timeBasis = CaptionContentTimeBasis(view.time_basis)
    documentSerial = view.document_serial
    managementRevision = view.management_revision
    selectionRevision = view.selection_revision
    nativeEpoch = view.epoch
    failure = nil
    self.storage = storage
  }
  public static func == (a: Self, b: Self) -> Bool {
    a.state == b.state && a.text == b.text && a.textComplete == b.textComplete
      && a.component == b.component && a.languageTag == b.languageTag && a.language == b.language
      && a.start == b.start && a.end == b.end && a.startLower == b.startLower
      && a.startUpper == b.startUpper && a.timeBasis == b.timeBasis
      && a.documentSerial == b.documentSerial && a.managementRevision == b.managementRevision
      && a.selectionRevision == b.selectionRevision && a.nativeEpoch == b.nativeEpoch
      && a.failure == b.failure
  }
}
public struct CaptionContentSnapshot: Sendable, Equatable {
  public let provenance: CaptionContentProvenance?
  public let clock: CaptionContentClock
  public let position: PlaybackTime
  /// A live pause retains the captured acquisition scope after its worker has retired.
  /// This flag concerns content acquisition, independently of any frozen output surface.
  public let frozen: Bool
  public let sampledAt: ContinuousClock.Instant
  public let revision: UInt64
  public let caption, superimpose: CaptionContentPlane
  init(
    provenance: CaptionContentProvenance?, clock: CaptionContentClock, position: PlaybackTime,
    revision: UInt64, caption: CaptionContentPlane, superimpose: CaptionContentPlane,
    frozen: Bool = false
  ) {
    self.frozen = frozen
    self.provenance = provenance
    self.clock = clock
    self.position = position
    self.revision = revision
    self.caption = caption
    self.superimpose = superimpose
    sampledAt = .now
  }
  // Clock progress is already delivered through .progress; sampling alone is not a content change.
  public static func == (a: Self, b: Self) -> Bool {
    a.provenance == b.provenance && a.clock == b.clock && a.frozen == b.frozen
      && a.caption == b.caption && a.superimpose == b.superimpose
  }
}

final class CaptionContentStorage: @unchecked Sendable {
  private let reservation: OpaquePointer
  init(adopting reservation: OpaquePointer) { self.reservation = reservation }
  deinit { kirino_caption_metadata_reservation_release(reservation) }
}

/// Serialized by PlaybackSession; native selection is immutable and never advances the watermark.
final class CaptionContentProjector: @unchecked Sendable {
  struct Planes: Sendable { let caption, superimpose: CaptionContentPlane }
  private struct Identity: Equatable {
    let store: UUID
    let observation: AcquisitionIdentity
    let component: PlaybackTrackID
    let epoch, serial, selection, management: UInt64
    let state, basis: UInt32
    let start, end, lower, upper: PlaybackTime
    let language: UInt32
    let tag: UInt8
    init(_ v: KirinoCaptionSnapshotView, store: CaptionStore) {
      self.store = store.identity
      observation = AcquisitionIdentity(v.observation)
      component = PlaybackTrackID(v.component)
      epoch = v.epoch
      serial = v.document_serial
      selection = v.selection_revision
      management = v.management_revision
      state = v.state.rawValue
      basis = v.time_basis.rawValue
      start = PlaybackTime(v.start)
      end = PlaybackTime(v.end)
      lower = PlaybackTime(v.start_lower)
      upper = PlaybackTime(v.start_upper)
      language = v.language
      tag = v.language_tag
    }
  }
  private struct CursorKey: Hashable {
    let store: UUID
    let source, acquisition, component, epoch, mutation, serial, selection, rejected: UInt64
    let state: UInt32
    let tag: UInt8?
  }
  private static func cursorKey(
    store: CaptionStore, at time: PlaybackTime,
    settings: CaptionSettings, revision: UInt64
  ) -> CursorKey? {
    var selection = KirinoCaptionSelection()
    selection.component = store.config.component
    selection.plane = store.config.plane
    selection.revision = revision
    let tag: UInt8? = if case .tag(let tag) = settings.language { tag } else { nil }
    if let tag {
      selection.has_language_tag = true
      selection.language_tag = tag
    }
    var cursor = KirinoCaptionContentCursor()
    let nativeTime = KirinoTime(
      value: time.value, timescale: time.timescale,
      epoch: store.config.epoch, valid: time.valid)
    guard
      kirino_apple_captions_content_cursor(store.native, &selection, nativeTime, &cursor)
        == KIRINO_OK
    else { return nil }
    return CursorKey(
      store: store.identity, source: store.config.source.value,
      acquisition: store.config.observation.acquisition_epoch,
      component: store.config.component.value,
      epoch: store.config.epoch,
      mutation: cursor.revision, serial: cursor.document_serial, selection: revision,
      rejected: kirino_apple_captions_stats(store.native).rejected,
      state: cursor.state.rawValue, tag: tag)
  }
  // Observation samples this allocation-free cursor, rather than the exact 50 Hz clock.
  static func observationRevision(
    timeline: CaptionTimeline?, catalog: PlaybackCatalog?,
    at time: PlaybackTime, settings: [CaptionPlane: CaptionSettings],
    revisions: [CaptionPlane: UInt64], expectedNativeEpoch: UInt64?
  ) -> UInt64 {
    var hash = Hasher()
    hash.combine(catalog?.sourceID)
    hash.combine(catalog?.observation.acquisitionEpoch)
    for plane in [CaptionPlane.caption, .superimpose] {
      let config = settings[plane] ?? .init()
      hash.combine(revisions[plane] ?? 0)
      guard let catalog else { continue }
      let component = config.selectedComponent(in: catalog.tracks, plane: plane)
      hash.combine(component)
      guard time.valid,
        let store = timeline?.stores.first(where: { $0.component == component && $0.plane == plane }
        ),
        expectedNativeEpoch == nil || store.config.epoch == expectedNativeEpoch
      else { continue }
      hash.combine(
        cursorKey(store: store, at: time, settings: config, revision: revisions[plane] ?? 0))
    }
    return UInt64(truncatingIfNeeded: hash.finalize())
  }
  private var projected: [CaptionPlane: (CursorKey, CaptionContentPlane)] = [:]
  private let budget: CaptionBudget?
  private var cached: [CaptionPlane: (Identity, CaptionContentPlane)] = [:]
  private(set) var materializations: UInt64 = 0
  private var limitedAt: (bytes: Int, snapshots: Int)?
  func retryIfCapacityImproved() -> Bool {
    guard let limitedAt, let usage = budget?.usage,
      usage.document_bytes < limitedAt.bytes || usage.snapshots < limitedAt.snapshots
    else { return false }
    self.limitedAt = nil
    projected.removeAll()
    return true
  }
  init(limits: PlaybackLimits, budget: CaptionBudget? = nil) {
    self.budget = budget ?? CaptionBudget(limits: limits)
  }
  func reset() {
    cached.removeAll()
    projected.removeAll()
    limitedAt = nil
  }
  func select(
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, at time: PlaybackTime,
    settings: [CaptionPlane: CaptionSettings], revisions: [CaptionPlane: UInt64],
    expectedNativeEpoch: UInt64? = nil
  ) -> Planes {
    func plane(_ plane: CaptionPlane) -> CaptionContentPlane {
      let config = settings[plane] ?? .init()
      let revision = revisions[plane] ?? 0
      let component = config.selectedComponent(in: catalog.tracks, plane: plane)
      let tag: UInt8? = if case .tag(let value) = config.language { value } else { nil }
      guard let component else {
        cached[plane] = nil
        return .init(
          state: config.component == .automatic ? .unobserved : .pending,
          languageTag: tag, selectionRevision: revision)
      }
      guard time.valid,
        let store = timeline?.stores.first(where: { $0.component == component && $0.plane == plane }
        )
      else {
        cached[plane] = nil
        return .init(
          state: .pending, component: component, languageTag: tag, selectionRevision: revision)
      }
      guard expectedNativeEpoch == nil || store.config.epoch == expectedNativeEpoch,
        store.config.source.value == catalog.sourceID.value,
        AcquisitionIdentity(store.config.observation) == catalog.observation
      else {
        cached[plane] = nil
        projected[plane] = nil
        return .init(
          state: .pending, component: component, languageTag: tag, selectionRevision: revision)
      }
      let cursor = Self.cursorKey(store: store, at: time, settings: config, revision: revision)
      if let cursor, let old = projected[plane], cursor == old.0 { return old.1 }
      // Release the previous projection before reserving its replacement. The
      // identity cache may still share it if only timeline bookkeeping changed.
      projected[plane] = nil
      let value: CaptionContentPlane
      do {
        value = try store.withSnapshot(at: time, settings: config, revision: revision) { snapshot in
          let view = kirino_caption_snapshot_view(snapshot)!.pointee
          guard PlaybackSourceID(value: view.source.value) == catalog.sourceID,
            AcquisitionIdentity(view.observation) == catalog.observation,
            view.epoch == store.config.epoch
          else {
            return .init(
              state: .pending, component: component, languageTag: tag, selectionRevision: revision)
          }
          let stats = kirino_apple_captions_stats(store.native)
          if view.state == KIRINO_CAPTION_PENDING || view.state == KIRINO_CAPTION_UNOBSERVED,
            stats.rejected > 0, stats.last_status != KIRINO_OK
          {
            let reason: CaptionContentFailure =
              stats.last_status == KIRINO_LIMIT
              ? .limit
              : stats.last_status == KIRINO_UNSUPPORTED
                ? .unsupported
                : .decodeFailed(code: Int32(stats.last_status.rawValue))
            return .init(
              state: .failed, component: component, languageTag: tag,
              selectionRevision: revision, failure: reason)
          }
          let identity = Identity(view, store: store)
          if let old = cached[plane], old.0 == identity { return old.1 }
          cached[plane] = nil
          var reservation: OpaquePointer?
          guard let budget,
            kirino_caption_budget_reserve_metadata(
              budget.native, view.text_size + MemoryLayout<CaptionContentPlane>.stride + 128,
              &reservation) == KIRINO_OK,
            let reservation
          else {
            return .init(
              state: .failed, component: component, languageTag: tag,
              selectionRevision: revision, failure: .limit)
          }
          let value = CaptionContentPlane(
            view, storage: CaptionContentStorage(adopting: reservation))
          cached[plane] = (identity, value)
          materializations &+= 1
          return value
        }
      } catch {
        let failure: CaptionContentFailure
        switch error as? PlaybackFailure {
        case .limit: failure = .limit
        case .unsupported: failure = .unsupported
        case .failed(let code): failure = .selectionFailed(code: code)
        default: failure = .selectionFailed(code: -1)
        }
        value = .init(
          state: .failed, component: component, languageTag: tag,
          selectionRevision: revision, failure: failure)
      }
      if let cursor { projected[plane] = (cursor, value) }
      return value
    }
    let result = Planes(caption: plane(.caption), superimpose: plane(.superimpose))
    if result.caption.failure == .limit || result.superimpose.failure == .limit,
      let usage = budget?.usage
    {
      limitedAt = (usage.document_bytes, usage.snapshots)
    } else {
      limitedAt = nil
    }
    return result
  }
}
