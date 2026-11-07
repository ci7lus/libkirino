// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeSIInformation: @unchecked Sendable {
  let handle: OpaquePointer
  init(adopting h: OpaquePointer) { handle = h }
  deinit { kirino_si_snapshot_release(handle) }
}
final class NativeCorrelation: @unchecked Sendable {
  let handle: OpaquePointer
  init(adopting h: OpaquePointer) { handle = h }
  deinit { kirino_clock_publication_release(handle) }
}
final class NativeClockProof: @unchecked Sendable {
  let handle: OpaquePointer
  init?(media: OpaquePointer) {
    var p: OpaquePointer?
    guard kirino_apple_media_detach_clock_proof(media, &p) == KIRINO_OK, let p else {
      return nil
    }
    handle = p
  }
  /// MMT positions need the playback timeline's origin to reach the history index timeline.
  func dvrPosition(
    scope: DVRReceptionScope, at time: PlaybackTime?, mmtTimelineOrigin: Int64? = nil
  ) throws
    -> DVRPresentedSourcePosition
  {
    var result = KirinoDVRSourcePosition()
    try checkDVRResult(
      kirino_owned_clock_proof_source_position(handle, &result), operation: .resolve,
      stage: .resolve)
    result.reception_id = scope.receptionID
    result.connection_revision = scope.connectionRevision
    if result.transport == KIRINO_DVR_TRANSPORT_TLV, let origin = mmtTimelineOrigin {
      result.has_timeline_origin = true
      result.timeline_origin_us = origin
    }
    return DVRPresentedSourcePosition(result, presentationTime: time)
  }
  deinit { kirino_owned_clock_proof_release(handle) }
}
struct NativeInformationPublication: @unchecked Sendable {
  let generation: UInt64
  let summary: KirinoAcquisitionSummary
  let format: InputFormatInformation
  let time: RecordingTimeInformation
  let si: NativeSIInformation?
  let clock: NativeCorrelation?
  let origin: NativeRecordingOrigin?
  /// The MMT media timeline the origin's media times are on.
  let mmtTimelineOrigin: Int64?
  let recordingStart: RecordingStartInformation
  let connection: UInt64
  let capabilities: InputCapabilitySnapshot?
  let transportCapabilities: TransportCapabilitySnapshot
  init(
    generation: UInt64, summary: KirinoAcquisitionSummary, format: InputFormatInformation,
    time: RecordingTimeInformation, si: NativeSIInformation?, clock: NativeCorrelation?,
    capabilities: InputCapabilitySnapshot? = nil, origin: NativeRecordingOrigin? = nil,
    recordingStart: RecordingStartInformation = .unobserved, connection: UInt64 = 0,
    transportCapabilities: TransportCapabilitySnapshot = .init(), mmtTimelineOrigin: Int64? = nil
  ) {
    self.generation = generation
    self.summary = summary
    self.format = format
    self.time = time
    self.si = si
    self.clock = clock
    self.capabilities = capabilities
    self.transportCapabilities = transportCapabilities
    self.origin = origin
    self.recordingStart = recordingStart
    self.connection = connection
    self.mmtTimelineOrigin = mmtTimelineOrigin
  }
  var stamp: InformationStamp { InformationStamp(summary) }
}
// The producer replaces one slot. Neither packet delivery nor optional readers
// enqueue jobs here. The worker alone accesses mutable analysis.
final class InformationMailbox: @unchecked Sendable {
  private let lock = NSLock()
  private var value: NativeInformationPublication?
  private var overhead: InformationStorage?
  let changes: AsyncStream<Void>
  private let continuation: AsyncStream<Void>.Continuation
  init() {
    let stream = AsyncStream.makeStream(of: Void.self, bufferingPolicy: .bufferingNewest(1))
    changes = stream.stream
    continuation = stream.continuation
  }
  deinit { continuation.finish() }
  func publish(_ v: NativeInformationPublication) {
    lock.withLock {
      if overhead == nil, let si = v.si {
        overhead = InformationStorage(si: si.handle, bytes: 32768)
      }
      value = v
    }
    continuation.yield(())
  }
  func latest() -> NativeInformationPublication? { lock.withLock { value } }
}
private final class InformationAdmission: @unchecked Sendable {
  private let lock = NSLock()
  private var active = 0
  func enter() -> Bool {
    lock.withLock {
      guard active < 8 else { return false }
      active += 1
      return true
    }
  }
  func leave() { lock.withLock { active -= 1 } }
}
actor InformationExecutor {
  nonisolated let invalidations = InformationInvalidations()
  private(set) var workStatistics = InformationWorkStatistics()
  private var content: (ServiceInformationSnapshot, ServiceContentValue)?
  func serviceContent(_ publication: NativeInformationPublication?) -> ServiceContentValue {
    let raw = convertServices(publication)
    if let content, content.0 === raw { return content.1 }
    let value = SemanticInformation.services(raw, sharing: content?.1)
    workStatistics.serviceMaterializations &+= 1
    content = (raw, value)
    return value
  }

  private var trackContents:
    (raw: [PlaybackTrack], content: [TrackContent], storage: InformationStorage)?
  func trackContent(_ raw: TrackInformationSnapshot, publication: NativeInformationPublication?)
    -> TrackInformationValue
  {
    if raw.tracks.isEmpty { return SemanticInformation.tracks(raw, contents: []) }
    if let old = trackContents,
      old.raw == raw.tracks
        || (old.content.count == raw.tracks.count
          && zip(old.content, raw.tracks).allSatisfy({ $0.0 == TrackContent($0.1) }))
    {
      trackContents = (raw.tracks, old.content, old.storage)
      return SemanticInformation.tracks(raw, contents: old.content, storage: old.storage)
    }
    let (bytes, overflow) = raw.tracks.count.multipliedReportingOverflow(
      by: MemoryLayout<TrackContent>.stride * 3 + 128)
    var (total, sumOverflow) = bytes.addingReportingOverflow(4096)
    for track in raw.tracks {
      let (languages, languageOverflow) = track.languages.count.multipliedReportingOverflow(by: 256)
      let (next, additionOverflow) = total.addingReportingOverflow(languages)
      total = next
      sumOverflow = sumOverflow || languageOverflow || additionOverflow
    }
    guard !overflow, !sumOverflow, let si = publication?.si,
      let storage = InformationStorage(
        si: si.handle, bytes: total,
        onRelease: { [invalidations] in invalidations.signal() })
    else {
      trackContents = nil
      return .init(
        state: .limited, tracks: [], audioSelection: .init(raw.audioSelection),
        videoSelection: .init(raw.videoSelection))
    }
    let mapped = raw.tracks.map(TrackContent.init)
    trackContents = (raw.tracks, mapped, storage)
    let current = trackContents!
    return SemanticInformation.tracks(raw, contents: current.content, storage: current.storage)
  }
  private nonisolated let admission = InformationAdmission()
  nonisolated func mmtEvidence(_ publication: NativeInformationPublication?) async
    -> MMTEvidenceSnapshot
  {
    guard admission.enter() else { return .init(state: .limited) }
    defer { admission.leave() }
    return await convertMMTEvidence(publication)
  }
  private struct MMTEvidenceKey: Equatable {
    let stamp: InformationStamp
    let hasSI, hasEvidence, unsupported: Bool
  }
  private var mmtEvidenceKey: MMTEvidenceKey?
  private var cachedMMTEvidence: MMTEvidenceSnapshot?
  private func convertMMTEvidence(_ publication: NativeInformationPublication?)
    -> MMTEvidenceSnapshot
  {
    guard let publication else {
      mmtEvidenceKey = nil
      cachedMMTEvidence = nil
      return .init()
    }
    let raw = publication.si.flatMap { kirino_si_snapshot_mmt_evidence($0.handle)?.pointee }
    let unsupported =
      publication.si != nil && raw == nil
      || publication.format.state == .identified && publication.format.inner != .mmt
    let stamp = InformationStamp(publication.summary, contentRevision: raw?.revision ?? 0)
    let key = MMTEvidenceKey(
      stamp: stamp, hasSI: publication.si != nil,
      hasEvidence: raw != nil, unsupported: unsupported)
    if mmtEvidenceKey == key, let cachedMMTEvidence {
      if cachedMMTEvidence.minimumCopyBytes == 0 { return cachedMMTEvidence }
      if let si = publication.si,
        kirino_si_available_copied_bytes(si.handle) < cachedMMTEvidence.minimumCopyBytes
      {
        return cachedMMTEvidence
      }
    }
    mmtEvidenceKey = key
    guard let si = publication.si else {
      let missing: InformationState =
        publication.summary.observation.acquisition_epoch == 0 ? .unobserved : .limited
      let value = MMTEvidenceSnapshot(stamp: stamp, state: unsupported ? .unsupported : missing)
      cachedMMTEvidence = value
      return value
    }
    let value = MMTEvidenceProjector.copy(
      si.handle, summary: publication.summary,
      onRelease: { [invalidations] in invalidations.signal() })
    cachedMMTEvidence = value
    return value
  }
  nonisolated func clock(_ result: AnalysisResult) async -> ClockInformationSnapshot {
    guard admission.enter() else {
      return ClockInformationSnapshot(observation: result.observation, state: .limited)
    }
    defer { admission.leave() }
    return await convertClock(result)
  }
  var cachedClock: ClockInformationSnapshot?
  nonisolated func services(_ p: NativeInformationPublication?) async
    -> ServiceInformationSnapshot
  {
    guard admission.enter() else { return .init(state: .limited, programState: .limited) }
    defer { admission.leave() }
    return await convertServices(p)
  }
  nonisolated func project(
    _ proof: NativeClockProof?, identity: PresentationIdentity?,
    publication p: NativeInformationPublication?, service: PlaybackServiceID?,
    at: PlaybackTime? = nil
  ) async -> PresentedProgramInformation {
    guard admission.enter() else {
      return .unknown(identity, reason: .limit)
    }
    defer { admission.leave() }
    return await projectOwned(
      proof, identity: identity, publication: p, service: service, at: at)
  }
  func reset() {
    mmtEvidenceKey = nil
    cachedMMTEvidence = nil
    cached = nil
    content = nil
    trackContents = nil
    serviceKey = nil
    projected = nil
    cachedTracks = nil
    cachedClock = nil
  }
  private struct ServiceKey: Equatable {
    let observation: AcquisitionIdentity?
    let content: UInt64
    let hasSI, unsupportedTransport: Bool
    let services, events, publishedServices, publishedEvents: AcquisitionValue
  }
  private var serviceKey: ServiceKey?
  private var cached: ServiceInformationSnapshot?
  private(set) var conversions: UInt64 = 0
  private func convertServices(_ p: NativeInformationPublication?) -> ServiceInformationSnapshot {
    guard let p else { return .init() }
    let published = p.si.flatMap { kirino_si_snapshot_view($0.handle)?.pointee }
    let unsupportedTransport =
      p.format.state == .identified && p.format.outer == .tlv && p.format.inner != .mmt
    let key = ServiceKey(
      observation: p.stamp.observation, content: p.summary.typed_content_revision,
      hasSI: p.si != nil, unsupportedTransport: unsupportedTransport,
      services: .init(state: .init(p.summary.services), reasons: p.summary.services.reasons),
      events: .init(state: .init(p.summary.events), reasons: p.summary.events.reasons),
      publishedServices: .init(
        state: .init(published?.published_services ?? .init()),
        reasons: published?.published_services.reasons ?? 0),
      publishedEvents: .init(
        state: .init(published?.published_events ?? .init()),
        reasons: published?.published_events.reasons ?? 0))
    if let cached, serviceKey == key {
      if cached.state != .limited && cached.programState != .limited { return cached }
      if let si = p.si, kirino_si_available_copied_bytes(si.handle) < cached.minimumCopyBytes {
        return cached
      }
    }
    serviceKey = key
    if unsupportedTransport {
      let value = ServiceInformationSnapshot(
        stamp: p.stamp, state: .unsupported, programState: .unsupported)
      cached = value
      return value
    }
    guard let si = p.si else {
      let state: InformationState =
        p.summary.observation.acquisition_epoch == 0 ? .unobserved : .limited
      let value = ServiceInformationSnapshot(stamp: p.stamp, state: state, programState: state)
      cached = value
      return value
    }
    let next = SIValueProjector.services(
      si.handle, sharing: cached,
      onRelease: { [invalidations] in invalidations.signal() })
    if next.state != .limited && next.programState != .limited
      && (cached?.state == .limited || cached?.programState == .limited
        || cached?.stamp.observation != next.stamp.observation
        || cached?.stamp.contentRevision != next.stamp.contentRevision)
    {
      conversions &+= 1
    }
    cached = next
    return next
  }
  private var cachedTracks: TrackInformationSnapshot?
  nonisolated func tracks(_ result: AnalysisResult) async -> TrackInformationSnapshot {
    guard admission.enter() else {
      return TrackInformationSnapshot(
        observation: result.observation, revision: 0, tracks: [], audioSelection: .initial,
        videoSelection: .initialVideo, state: .limited)
    }
    defer { admission.leave() }
    return await convertTracks(result)
  }
  private func convertTracks(_ result: AnalysisResult) -> TrackInformationSnapshot {
    if let cachedTracks { return cachedTracks }
    let empty = TrackInformationSnapshot(
      observation: result.observation, revision: 0, tracks: [], audioSelection: .initial,
      videoSelection: .initialVideo,
      state: !result.unsupported.intersection(.media).isEmpty
        ? .unsupported
        : !result.omitted.intersection(.media).isEmpty ? .limited : .unobserved)
    guard let handle = result.handle, let view = kirino_analysis_result_view(handle)?.pointee,
      let media = view.media, let v = kirino_media_catalog_view(media)?.pointee
    else { return empty }
    let native = buffer(v.tracks, v.track_count)
    var bytes = 4096 + native.count * (MemoryLayout<PlaybackTrack>.stride * 3 + 256)
    for t in native { bytes += t.language_count * 256 }
    var raw: OpaquePointer?
    guard kirino_analysis_result_reserve_copied_bytes(handle, bytes, &raw) == KIRINO_OK, let raw
    else {
      return TrackInformationSnapshot(
        observation: result.observation, revision: v.revision, tracks: [],
        audioSelection: .initial, videoSelection: .initialVideo, state: .limited)
    }
    let snapshot = TrackInformationSnapshot(
      observation: AcquisitionIdentity(v.observation), revision: v.revision,
      tracks: native.map(PlaybackTrack.init), audioSelection: .initial,
      videoSelection: .initialVideo, state: InformationState(view.state.tracks),
      storage: InformationStorage(adopting: raw))
    cachedTracks = snapshot
    return snapshot
  }
  private struct ProjectionKey: Equatable {
    let identity: PresentationIdentity
    let time: PlaybackTime
    let service: PlaybackServiceID
    let clock, history: UInt64
    let stamp: InformationStamp
  }
  private var projected: (ProjectionKey, PresentedProgramInformation, Int)?
  private func projectOwned(
    _ proof: NativeClockProof?, identity: PresentationIdentity?,
    publication p: NativeInformationPublication?, service: PlaybackServiceID?, at: PlaybackTime?
  ) -> PresentedProgramInformation {
    guard let identity else { return .unknown() }
    guard let p, p.generation == identity.scope.generation,
      p.stamp.observation?.source == identity.scope.sourceID, let si = p.si,
      let clock = p.clock, let proof, let service
    else { return .unknown(identity) }
    let key = ProjectionKey(
      identity: identity, time: at ?? identity.pts, service: service,
      clock: p.summary.clock_mapping_revision, history: p.summary.program_history_revision,
      stamp: p.stamp)
    if let c = projected, c.0 == key {
      if c.1.reason != .limit
        || kirino_si_available_copied_bytes(si.handle) < c.2
      {
        return c.1
      }
    }
    workStatistics.programProjections &+= 1
    var out: OpaquePointer?
    var time = key.time.native
    time.epoch = identity.nativeEpoch
    let status = kirino_owned_clock_proof_project(
      proof.handle, si.handle, clock.handle,
      KirinoServiceID(
        source: KirinoSourceID(value: service.sourceID.value), value: service.value),
      identity.trackID.native, identity.nativeEpoch, identity.scope.epoch, time, &out)
    guard status == KIRINO_OK, let out else {
      return .unknown(
        identity, stamp: p.stamp, reason: .limit)
    }
    defer { kirino_program_projection_release(out) }
    let result = SIValueProjector.projection(
      kirino_program_projection_view(out)!.pointee, si: si.handle, identity: identity,
      stamp: p.stamp, onRelease: { [invalidations] in invalidations.signal() })
    projected = (key, result.0, result.1)
    return result.0
  }
}
