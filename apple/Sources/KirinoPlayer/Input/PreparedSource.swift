// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct PlaybackSourceID: Sendable, Hashable, Codable {
  public let value: UInt64
}
public struct AcquisitionIdentity: Sendable, Hashable, Codable {
  public let source: PlaybackSourceID
  public let acquisitionEpoch: UInt64
  init(source: PlaybackSourceID, acquisitionEpoch: UInt64) {
    self.source = source
    self.acquisitionEpoch = acquisitionEpoch
  }
  init(_ value: KirinoObservationID) {
    source = PlaybackSourceID(value: value.source.value)
    acquisitionEpoch = value.acquisition_epoch
  }
}
public enum CapabilityAvailability: Sendable, Equatable {
  case unknown, available, unavailable, unsupported
}
public struct InputIdentityEvidence: Sendable, Equatable {
  public enum Confidence: Sendable, Equatable { case verified, uncertain }
  public enum Basis: Sendable, Equatable { case fileAttributes, strongETag, lastModified, none }
  public let confidence: Confidence
  public let basis: Basis
}
public struct SeekTimeRange: Sendable, Equatable {
  public enum Evidence: Sendable, Equatable {
    case containerTiming, boundedEndpoints, observedMedia, index
  }
  public let evidence: Evidence
  public let start: PlaybackTime
  public let end: PlaybackTime
}
public enum InputCapabilityEvidence: Sendable, Equatable {
  case unobserved, fileAttributes, validatedHTTPRange, httpResponse
}
public enum RecordingCacheState: Sendable, Equatable { case inactive, hit, miss }
/// Why requested buffering (live DVR or the remote recording cache) is off.
public enum BufferingUnsupportedReason: Sendable, Equatable {
  /// The remote recording cache indexes TS only; MMT recordings play unbuffered.
  case mmtTransport
}
public enum BufferingAvailability: Sendable, Equatable {
  /// No buffering was requested.
  case inactive
  case active
  /// Buffering was requested but the input plays unbuffered.
  case unsupported(BufferingUnsupportedReason)
}
public struct InputCapabilitySnapshot: Sendable, Equatable {
  public let sourceID: PlaybackSourceID
  public let revision: UInt64
  public let finite: Bool
  public let reopenable: Bool
  public let byteLength: UInt64?
  public let byteSeek: CapabilityAvailability
  public let timeSeek: CapabilityAvailability
  /// Whether a commercial skip can run on this source: finite, seekable with
  /// a known length, MPEG-2 TS, and a continuous timeline. MMT is unsupported.
  /// A skip also needs a selected audio track when it starts.
  public let commercialSkip: CapabilityAvailability
  public let knownTimeRange: SeekTimeRange?
  public let identityEvidence: InputIdentityEvidence
  public let evidence: InputCapabilityEvidence
  public let recordingTime: RecordingTimeInformation?
  public let recordingCache: RecordingCacheState
  public let buffering: BufferingAvailability
  init(
    sourceID: PlaybackSourceID, revision: UInt64, finite: Bool, reopenable: Bool,
    byteLength: UInt64?, byteSeek: CapabilityAvailability, timeSeek: CapabilityAvailability,
    commercialSkip: CapabilityAvailability = .unknown, knownTimeRange: SeekTimeRange?,
    identityEvidence: InputIdentityEvidence,
    evidence: InputCapabilityEvidence, recordingTime: RecordingTimeInformation? = nil,
    recordingCache: RecordingCacheState = .inactive, buffering: BufferingAvailability = .inactive
  ) {
    self.sourceID = sourceID
    self.revision = revision
    self.finite = finite
    self.reopenable = reopenable
    self.byteLength = byteLength
    self.byteSeek = byteSeek
    self.timeSeek = timeSeek
    self.commercialSkip = commercialSkip
    self.knownTimeRange = knownTimeRange
    self.identityEvidence = identityEvidence
    self.evidence = evidence
    self.recordingTime = recordingTime
    self.recordingCache = recordingCache
    self.buffering = buffering
  }
  /// Whether nothing an app can act on differs, only how far the input was read.
  func differsOnlyInReadProgress(from other: Self) -> Bool {
    let sameTime =
      switch (recordingTime, other.recordingTime) {
      case (nil, nil): true
      case (let time?, let old?): time.differsOnlyInReadProgress(from: old)
      default: false
      }
    return sameTime && sourceID == other.sourceID && finite == other.finite
      && reopenable == other.reopenable && byteLength == other.byteLength
      && byteSeek == other.byteSeek && timeSeek == other.timeSeek
      && commercialSkip == other.commercialSkip && knownTimeRange == other.knownTimeRange
      && identityEvidence == other.identityEvidence && evidence == other.evidence
      && recordingCache == other.recordingCache && buffering == other.buffering
  }
}

enum OpenPurpose: Sendable {
  case prepare, recordingSeek, liveReconnect, durationProbe, dvrPlayback
}
final class SourceIdentity: @unchecked Sendable {
  let handle: OpaquePointer
  let id: PlaybackSourceID
  init() throws {
    var result: OpaquePointer?
    guard kirino_source_identity_create(&result) == KIRINO_OK, let result else {
      throw InputFailure.noMemory
    }
    handle = result
    id = PlaybackSourceID(value: kirino_source_identity_id(result).value)
  }
  init(retaining handle: OpaquePointer) {
    kirino_source_identity_retain(handle)
    self.handle = handle
    id = PlaybackSourceID(value: kirino_source_identity_id(handle).value)
  }
  deinit { kirino_source_identity_release(handle) }
}
final class NativeAnalysis: @unchecked Sendable {
  let handle: OpaquePointer
  private let dvrReader: NativeDVRReader?
  var observesDVRRecordingOrigin: Bool { dvrReader != nil }
  init(
    identity: SourceIdentity, transport: MediaTransport, service: PlaybackServiceSelector,
    observeClock: Bool = true, origin: NativeRecordingOrigin? = nil,
    policy: AssumedContinuityPolicy = .disabled, dvrReader: NativeDVRReader? = nil,
    rawDVRSeed: PendingRawDVRSeed? = nil
  ) throws {
    self.dvrReader = transport == .ts ? dvrReader : nil
    var config = KirinoAnalysisConfig()
    config.identity = identity.handle
    config.transport = transport.native
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    config.selection = service.native
    config.observe_clock = observeClock
    config.assume_origin_continuity = policy.enabled
    if let limit = policy.elapsedLimit, limit.valid, limit.value > 0 {
      config.assumed_elapsed_limit = KirinoTime(
        value: limit.value, timescale: limit.timescale, epoch: 0, valid: true)
    }
    var result: OpaquePointer?
    let status = kirino_analysis_create(&config, &result)
    guard status == KIRINO_OK, let result else {
      throw MediaOpenFailure(
        phase: .analysisCreate,
        error: Self.inputFailure(status), nativeStatus: status)
    }
    handle = result
    if let origin {
      let seeded = kirino_analysis_seed_recording_origin(result, origin.handle)
      // Every stored property is set, so a throw here still runs deinit,
      // which destroys the handle.
      guard seeded == KIRINO_OK else {
        throw MediaOpenFailure(
          phase: .analysisSeed,
          error: Self.inputFailure(seeded), nativeStatus: seeded)
      }
    }
    if transport == .mmt, let dvrReader, let rawDVRSeed {
      // Optional metadata admission only. OK means pending actual parser
      // confirmation, not a publication; every refusal keeps A/V usable.
      _ = kirino_dvr_reader_seed_live_recording_origin(
        dvrReader.handle, result,
        rawDVRSeed.origin.handle, rawDVRSeed.reception.receptionID,
        rawDVRSeed.reception.connectionRevision)
    }
    refreshRecordingOrigin()
  }
  func refreshRecordingOrigin() {
    guard let dvrReader else { return }
    _ = kirino_dvr_reader_update_recording_origin(dvrReader.handle, handle)
  }
  deinit { kirino_analysis_destroy(handle) }
  private static func inputFailure(_ status: KirinoStatus) -> InputFailure {
    switch status {
    case KIRINO_SOURCE_CHANGED: .sourceChanged
    case KIRINO_UNSUPPORTED: .unsupported
    case KIRINO_LIMIT: .resourceLimit
    case KIRINO_NO_MEMORY: .noMemory
    case KIRINO_CANCELLED: .cancelled
    case KIRINO_INVALID_DATA: .invalidRequest
    default: .ioError
    }
  }
}
struct OpenedRawInput: Sendable {
  let driver: any InputDriver
  let identity: SourceIdentity
  let id = UUID()
  let identityEvidence: InputIdentityEvidence
  let connection: UInt64
  let isPrimary: Bool
  var dvrClock: DVRClockBinding? = nil
  var sourceID: PlaybackSourceID { identity.id }
}
final class PreparedSource: @unchecked Sendable {
  let source: PlaybackSource
  private let context: PlaybackSourceContext?
  private let connectionTimeout: TimeInterval
  private let readStallRecoveryDelay: Duration?
  private let capacity: Int
  private let sharedLive: LiveInputSession?
  private var liveReader: SharedLiveInput?
  var liveReaderFellBehind: Bool { lock.withLock { liveReader?.fellBehind ?? false } }
  var liveReaderState: PlaybackInputQueueState? { lock.withLock { liveReader }?.failureState }
  private let bufferingRequired: Bool
  #if DEBUG
    func diagnosticSnapshot() -> InputDiagnosticSnapshot {
      if let sharedLive { return sharedLive.diagnosticPublisher.load() }
      if let remoteRecording { return remoteRecording.diagnosticSnapshot() }
      let (current, revision) = lock.withLock { (primaryHTTP, connection) }
      if let current {
        let value = current.diagnosticSnapshot()
        if lock.withLock({ connection == revision && primaryHTTP === current }) { return value }
        return .init(observedAt: diagnosticUptime(), sourceKind: value.sourceKind)
      }
      let kind: String
      switch source {
      case .file: kind = "file"
      case .http(let request): kind = request.kind == .live ? "httpLive" : "httpRecording"
      }
      return .init(observedAt: diagnosticUptime(), sourceKind: kind)
    }
  #endif
  private let remoteRecording: RemoteRecordingInput?
  var recordingCacheByteRange: Range<UInt64>? { remoteRecording?.recordingCacheByteRange }
  private enum DVRSource {
    case history(DVRPlaybackSource)
    case live(owner: DVRSession)
  }
  private var dvr: DVRSource?
  // Set when requested buffering cannot hold this input; playback continues unbuffered.
  private var bufferingUnsupported: BufferingUnsupportedReason?
  private var bufferingAvailability: BufferingAvailability {
    guard bufferingRequired || remoteRecording != nil || dvr != nil else { return .inactive }
    return bufferingUnsupported.map { .unsupported($0) } ?? .active
  }
  private let service: PlaybackServiceSelector
  private let lock = NSLock()
  private var identity: SourceIdentity
  private var connection: UInt64 = 0
  private var latestCapabilities: InputCapabilitySnapshot?
  private var latestFormat: KirinoInputInfo?
  private struct ScopedDVRRecordingOrigin {
    let origin: NativeRecordingOrigin
    let timeline: Int64?
    let owner, scope, input: ObjectIdentifier
    let dvrID, epoch: UInt64
    let reception: DVRReceptionScope
    let transport: KirinoDVRTransport
    init(_ current: DVRPlaybackSource, origin: NativeRecordingOrigin, timeline: Int64?) {
      self.origin = origin
      self.timeline = timeline
      owner = ObjectIdentifier(current.owner)
      scope = ObjectIdentifier(current.scope)
      input = ObjectIdentifier(current.input)
      dvrID = current.requested.native.dvr_id
      epoch = current.requested.time.epoch
      reception = current.reception
      transport = current.requested.native.transport
    }
    var hasKnownCoordinates: Bool {
      origin.information.mediaOrigin != nil && origin.information.estimatedDate != nil
    }
    func matches(_ next: DVRPlaybackSource) -> Bool {
      owner == ObjectIdentifier(next.owner) && scope == ObjectIdentifier(next.scope)
        && input == ObjectIdentifier(next.input)
        && dvrID == next.requested.native.dvr_id
        && epoch == next.requested.time.epoch && transport == next.requested.native.transport
        && reception.receptionID == next.reception.receptionID
        && reception.connectionRevision == next.reception.connectionRevision
        && origin.information.sourceID == next.scope.identity.id
        && origin.information.serviceID == PlaybackServiceID(next.requested.native.service)
        && (!next.clock.isTLV || (timeline != nil && timeline == next.clock.mmtTimelineOrigin))
    }
  }
  private var retainedOrigin: NativeRecordingOrigin?
  // A canonical history publication is never used as the live input's metadata.
  private var scopedDVRRecordingOrigin: ScopedDVRRecordingOrigin?
  private var pendingRawDVRSeed: PendingRawDVRSeed?
  private var retainedTimeline: Int64?
  private var timeState = RecordingTimeState()
  private var primaryOpenID: UUID?
  private var baseline: InputWitness? { context?.witness }
  private var primaryHTTP: HTTPInput?
  private var durationProbeConnection: UInt64?
  private var initializationPrefix: Data?
  private var recordingCache = RecordingCacheState.inactive
  init(
    _ context: PlaybackSourceContext, service: PlaybackServiceSelector = .automatic,
    capacity: Int = 65536,
    buffering: DVRConfiguration? = nil, connectionTimeout: TimeInterval = 60,
    readStallRecoveryDelay: Duration? = nil
  ) throws {
    let source = context.source
    self.context = context
    self.connectionTimeout = connectionTimeout
    self.readStallRecoveryDelay = readStallRecoveryDelay
    sharedLive = nil
    bufferingRequired = false
    dvr = nil
    self.source = source
    self.capacity = capacity
    self.service = service
    let identity = try context.makeIdentity()
    if case .canonical(let selected) = service, selected.sourceID != identity.id {
      throw InputFailure.sourceChanged
    }
    self.identity = identity
    if case .http(let request) = source, request.kind == .recording,
      let buffering, buffering.buffers.pastBufferBytes > 0
    {
      remoteRecording = try RemoteRecordingInput(
        request: request, identity: identity,
        configuration: buffering, capacity: capacity,
        connectionTimeout: connectionTimeout, sourceContext: context)
    } else {
      remoteRecording = nil
    }
  }
  init(
    sharedLive: LiveInputSession, service: PlaybackServiceSelector = .automatic,
    bufferingRequired: Bool = false
  ) throws {
    self.bufferingRequired = bufferingRequired
    context = nil
    connectionTimeout = 60
    readStallRecoveryDelay = nil
    source = .http(sharedLive.request)
    remoteRecording = nil
    dvr = nil
    self.sharedLive = sharedLive
    capacity = 0
    self.service = service
    identity = try SourceIdentity()
  }
  init(dvr: DVRPlaybackSource, retaining previous: PreparedSource? = nil) {
    bufferingRequired = true
    context = nil
    connectionTimeout = 60
    readStallRecoveryDelay = nil
    self.dvr = .history(dvr)
    remoteRecording = nil
    sharedLive = dvr.input
    source = .http(dvr.input.request)
    capacity = 0
    service = dvr.clock.tsServiceID.map { .ts(serviceID: $0) } ?? .automatic
    identity = dvr.scope.identity
    let pending = previous?.rawDVRSeed(for: dvr)
    if let retained = previous?.recordingOrigin(for: dvr),
      pending == nil || retained.origin.information.estimatedDate != nil
    {
      retainedOrigin = retained.origin
      retainedTimeline = retained.timeline
      if retained.hasKnownCoordinates { scopedDVRRecordingOrigin = retained }
    } else {
      pendingRawDVRSeed = pending
    }
  }
  private func rawDVRSeed(for next: DVRPlaybackSource) -> PendingRawDVRSeed? {
    lock.withLock {
      guard let pending = pendingRawDVRSeed, pending.matches(next) else { return nil }
      if case .history(let current) = dvr {
        guard current.owner === next.owner, current.scope === next.scope,
          current.requested.native.dvr_id == next.requested.native.dvr_id,
          current.requested.time.epoch == next.requested.time.epoch,
          connection == 0 || connection == current.reception.connectionRevision
        else { return nil }
      } else {
        guard sharedLive === next.input,
          connection == pending.reception.connectionRevision
        else { return nil }
      }
      return pending
    }
  }
  // Called only while lock is held. Opened history always uses its latest
  // publication, including an unknown or contradicted state.
  private func currentHistoryRecordingOrigin() -> ScopedDVRRecordingOrigin? {
    guard case .history(let current) = dvr else { return nil }
    if connection == current.reception.connectionRevision {
      guard let retainedOrigin else { return nil }
      return ScopedDVRRecordingOrigin(current, origin: retainedOrigin, timeline: retainedTimeline)
    }
    guard connection == 0, let retained = scopedDVRRecordingOrigin,
      retained.hasKnownCoordinates, retained.matches(current)
    else { return nil }
    return retained
  }
  private func recordingOrigin(for next: DVRPlaybackSource) -> ScopedDVRRecordingOrigin? {
    lock.withLock {
      if case .history = dvr {
        guard let retained = currentHistoryRecordingOrigin(), retained.matches(next) else {
          return nil
        }
        return retained
      }
      guard case .live = dvr, sharedLive === next.input,
        connection == next.reception.connectionRevision,
        let retained = scopedDVRRecordingOrigin, retained.matches(next)
      else { return nil }
      return retained
    }
  }
  var isDVR: Bool { currentDVR != nil }
  func associatedDVR() async -> DVRSession? {
    if let owner = lock.withLock({ () -> DVRSession? in
      switch dvr {
      case .history(let payload): return payload.owner
      case .live(let owner): return owner
      case nil: return nil
      }
    }) {
      return owner
    }
    return await sharedLive?.registeredDVR()
  }
  var currentDVR: DVRPlaybackSource? {
    lock.withLock {
      if case .history(let payload) = dvr { return payload }
      return nil
    }
  }
  var receptionScope: DVRReceptionScope? {
    lock.withLock {
      if case .history(let payload) = dvr { return payload.reception }
      return sharedLive != nil && connection > 0
        ? DVRReceptionScope(receptionID: connection, connectionRevision: connection) : nil
    }
  }
  var isLive: Bool {
    if case .http(let request) = source { return request.kind == .live }
    return false
  }
  var sourceID: PlaybackSourceID { lock.withLock { identity.id } }
  func adoptRecordingOrigin(
    _ origin: NativeRecordingOrigin, timeline: Int64? = nil,
    connection expected: UInt64
  ) -> Bool {
    lock.withLock {
      guard expected == connection, origin.information.sourceID == identity.id,
        retainedOrigin == nil || origin.information.revision >= retainedOrigin!.information.revision
      else { return false }
      retainedOrigin = origin
      if case .history(let current) = dvr {
        if origin.information.mediaOrigin != nil, origin.information.estimatedDate != nil,
          origin.information.serviceID == PlaybackServiceID(current.requested.native.service),
          !current.clock.isTLV
            || ((timeline ?? retainedTimeline) != nil
              && (timeline ?? retainedTimeline) == current.clock.mmtTimelineOrigin)
        {
          pendingRawDVRSeed = nil
        }
      } else if let sharedLive, case .mmt = origin.information.transport,
        origin.information.headCoverage, origin.information.mediaOrigin != nil
      {
        pendingRawDVRSeed = PendingRawDVRSeed(
          origin: origin, input: sharedLive,
          reception: .init(receptionID: expected, connectionRevision: expected))
      }
      if let timeline { retainedTimeline = timeline }
      return true
    }
  }
  private var commercialDetectionUnavailable = false
  func disableCommercialSkip() { lock.withLock { commercialDetectionUnavailable = true } }
  static func commercialSkipAvailability(
    finite: Bool, seekable: Bool, length: UInt64?, inner: KirinoInputInner,
    timelineDiscontinuous: Bool
  ) -> CapabilityAvailability {
    guard inner == KIRINO_INNER_TS else { return .unsupported }
    return finite && seekable && (length ?? 0) > 0 && !timelineDiscontinuous
      ? .available : .unavailable
  }
  /// The MMT media timeline of this source's earlier demux. A demux opened at
  /// a byte position continues it, so the retained origin applies there.
  var mmtTimelineOrigin: Int64? { lock.withLock { retainedTimeline } }
  var recordingStart: RecordingStartInformation {
    lock.withLock { retainedOrigin?.information ?? .unobserved }
  }
  func openDurationProbe(for primary: OpenedRawInput) async throws -> OpenedRawInput {
    let current = lock.withLock {
      primary.isPrimary && primary.connection == connection
        && primary.id == primaryOpenID
    }
    guard current else { throw InputFailure.cancelled }
    return try await open(purpose: .durationProbe)
  }
  func primaryHTTPInput(for opened: OpenedRawInput) -> HTTPInput? {
    lock.withLock {
      opened.isPrimary && opened.connection == connection
        && opened.id == primaryOpenID ? primaryHTTP : nil
    }
  }
  func finishInitialization(for opened: OpenedRawInput) {
    if let prefix = primaryHTTPInput(for: opened)?.recordingBootstrap?.finishInitialization(),
      !prefix.isEmpty
    {
      lock.withLock {
        if opened.connection == connection, initializationPrefix == nil {
          initializationPrefix = prefix
        }
      }
    }
  }
  func enablePlaybackReadRecovery(for opened: OpenedRawInput) {
    lock.withLock {
      guard opened.isPrimary, opened.connection == connection,
        opened.id == primaryOpenID
      else { return }
      primaryHTTP?.setReadStallRecoveryDelay(readStallRecoveryDelay)
    }
  }
  private func installBootstrap(_ primary: HTTPInput, deferred: Bool, byteLimit: Int, prefix: Data?)
    throws
  {
    guard case .http(let request) = source, request.kind == .recording,
      primary.capabilities.seekable, let length = primary.capabilities.length,
      length > 0, length <= UInt64(Int64.max),
      case .http(let expected) = primary.identityWitness
    else { return }
    let capacity = self.capacity
    let timeout = connectionTimeout
    let bootstrap = try HTTPRecordingBootstrap(
      input: primary,
      initialOffset: deferred && prefix == nil ? nil : 0, maximumInitializationBytes: byteLimit,
      initializationPrefix: prefix
    ) { start, end in
      HTTPInput(
        request: request, capacity: capacity, expected: expected,
        connectionTimeout: timeout, coalescingReads: true,
        startOffset: start, rangeEnd: end)
    }
    primary.installRecordingBootstrap(bootstrap)
  }
  func open(
    purpose: OpenPurpose, seek: RecordingSeekTarget? = nil,
    initializationByteLimit: Int = 16 * 1024 * 1024 + MediaTransport.probePrefixBytes
  ) async throws -> OpenedRawInput {
    guard !Task.isCancelled else { throw InputFailure.cancelled }
    let prefix: Data?
    if purpose == .recordingSeek, case .mediaTime = seek {
      prefix = lock.withLock {
        baseline?.evidence.confidence == .verified ? initializationPrefix : nil
      }
    } else {
      prefix = nil
    }
    let deferredUntilSeek: Bool
    if prefix != nil {
      deferredUntilSeek = true
    } else if purpose == .recordingSeek, seek?.startsAtByte == true {
      deferredUntilSeek = true
    } else {
      deferredUntilSeek = false
    }
    if let playback = currentDVR {
      if purpose == .liveReconnect {
        try await playback.owner.prepareLiveReturn()
        guard !Task.isCancelled else { throw InputFailure.cancelled }
      } else {
        guard purpose == .dvrPlayback else { throw InputFailure.unsupported }
        let opened = try playback.open()
        lock.withLock {
          connection = opened.connection
          primaryOpenID = opened.id
        }
        return opened
      }
    }
    if let sharedLive {
      let lease = try await sharedLive.attach(.livePlayback)
      let opened = OpenedRawInput(
        driver: lease.driver, identity: lease.identity,
        identityEvidence: lease.driver.identityWitness.evidence,
        connection: lease.connectionRevision, isPrimary: true)
      lock.withLock {
        if case .history(let playback) = dvr {
          let latest = currentHistoryRecordingOrigin()
          // Replace with the latest exact state; never fall back to an
          // older good publication when this history no longer qualifies.
          if let latest, latest.hasKnownCoordinates, latest.matches(playback),
            latest.input == ObjectIdentifier(sharedLive),
            latest.reception.connectionRevision == lease.connectionRevision
          {
            scopedDVRRecordingOrigin = latest
          } else {
            scopedDVRRecordingOrigin = nil
          }
        } else if identity.id != lease.identity.id || connection != lease.connectionRevision {
          scopedDVRRecordingOrigin = nil
        }
        if identity.id != lease.identity.id || connection != lease.connectionRevision {
          retainedOrigin = nil
          pendingRawDVRSeed = nil
          retainedTimeline = nil
        }
        if case .history(let playback) = dvr {
          dvr = .live(owner: playback.owner)
          // The history reader's origin and MMT timeline belong to the
          // history identity, not the live input joined here.
          retainedOrigin = nil
          pendingRawDVRSeed = nil
          retainedTimeline = nil
        }
        liveReader = lease.driver
        identity = lease.identity
        connection = lease.connectionRevision
        latestFormat = nil
        timeState.beginObservation(retainingMeasurement: false)
        primaryOpenID = opened.id
      }
      return opened
    }
    if let remoteRecording, purpose != .durationProbe {
      // A cache hit may reuse the HTTP transfer, but its new seek still
      // needs the full preparation budget until preroll is complete.
      lock.withLock {
        primaryOpenID = nil
        primaryHTTP?.setReadStallRecoveryDelay(nil)
      }
      let admission: RecordingCacheAdmission
      switch (purpose, seek) {
      case (.recordingSeek, .mediaTime(let time)):
        admission = try await remoteRecording.makeReader(at: time)
      case (.recordingSeek, .byteOffset(_, let cache?)):
        admission = try await remoteRecording.makeReader(
          at: cache.mediaTime, serviceID: cache.serviceID)
      default:
        admission = .miss
      }
      let opened: OpenedRawInput
      if case .hit(let hit, _) = admission {
        opened = hit
        lock.withLock { recordingCache = .hit }
      } else {
        opened = try await remoteRecording.openFresh(deferredUntilSeek: deferredUntilSeek)
        if let primary = remoteRecording.currentHTTPInput {
          try installBootstrap(
            primary, deferred: deferredUntilSeek, byteLimit: initializationByteLimit, prefix: prefix
          )
        }
        lock.withLock { recordingCache = purpose == .recordingSeek ? .miss : .inactive }
      }
      lock.withLock {
        connection = opened.connection
        primaryOpenID = opened.id
        latestFormat = nil
        timeState.beginObservation(retainingMeasurement: true)
        primaryHTTP = remoteRecording.currentHTTPInput
      }
      return opened
    }
    let owner = try lock.withLock { () throws -> (SourceIdentity, UInt64, InputWitness?) in
      guard connection < UInt64.max else { throw InputFailure.noMemory }
      if purpose == .liveReconnect || (isLive && purpose == .prepare && connection > 0) {
        guard isLive else { throw InputFailure.invalidRequest }
        identity = try SourceIdentity()
        retainedOrigin = nil
        scopedDVRRecordingOrigin = nil
        pendingRawDVRSeed = nil
        retainedTimeline = nil
      }
      if purpose == .recordingSeek || purpose == .durationProbe {
        guard !isLive, let baseline else { throw InputFailure.unsupported }
        if case .http(let witness) = baseline, !witness.rangeValidated {
          throw InputFailure.unsupported
        }
      }
      if purpose != .durationProbe {
        connection += 1
        latestFormat = nil
        primaryOpenID = nil
        timeState.beginObservation(retainingMeasurement: !isLive)
      }
      return (identity, connection, isLive ? nil : baseline)
    }
    if purpose == .durationProbe, case .http = source {
      let primary = try lock.withLock { () throws -> HTTPInput in
        guard owner.1 == connection, let primaryHTTP,
          durationProbeConnection != connection
        else { throw InputFailure.unsupported }
        durationProbeConnection = connection
        return primaryHTTP
      }
      guard let bootstrap = primary.recordingBootstrap else { throw InputFailure.unsupported }
      return OpenedRawInput(
        driver: try bootstrap.makeProbe(), identity: owner.0,
        identityEvidence: primary.identityWitness.evidence,
        connection: owner.1, isPrimary: false)
    }
    guard let context else { throw InputFailure.invalidRequest }
    let driver = context.makeDriver(
      capacity: capacity, connectionTimeout: connectionTimeout,
      coalescingReads: purpose == .durationProbe, deferredUntilSeek: deferredUntilSeek)
    do {
      _ = try await driver.open()
      guard !Task.isCancelled else { throw InputFailure.cancelled }
      let witness = driver.identityWitness
      try owner.2?.validate(reopening: witness)
      if let primary = driver as? HTTPInput {
        try installBootstrap(
          primary, deferred: deferredUntilSeek, byteLimit: initializationByteLimit, prefix: prefix)
      }
      let evidence = try lock.withLock {
        guard owner.1 == connection else { throw InputFailure.cancelled }
        let evidence = try context.accept(witness)
        if purpose != .durationProbe {
          primaryHTTP = driver as? HTTPInput
        }
        return evidence
      }
      let opened = OpenedRawInput(
        driver: driver, identity: owner.0,
        identityEvidence: evidence, connection: owner.1,
        isPrimary: purpose != .durationProbe)
      if opened.isPrimary {
        try lock.withLock {
          guard opened.connection == connection else { throw InputFailure.cancelled }
          primaryOpenID = opened.id
        }
      }
      return opened
    } catch {
      driver.cancel()
      await driver.join()
      throw error
    }
  }
  func mediaAnalysis(for opened: OpenedRawInput, transport: MediaTransport) throws -> NativeAnalysis
  {
    let (origin, policy, rawSeed) = try lock.withLock {
      () throws -> (NativeRecordingOrigin?, AssumedContinuityPolicy, PendingRawDVRSeed?) in
      guard opened.isPrimary, opened.connection == connection, opened.id == primaryOpenID else {
        throw InputFailure.cancelled
      }
      _ = try context?.accept(opened.driver.identityWitness)
      var historyDVR = false
      if case .history = dvr { historyDVR = true }
      var isHTTP = false
      if case .http = source { isHTTP = true }
      let policy = AssumedContinuityPolicy.make(
        transport: transport, isLive: isLive, isDVR: historyDVR,
        finite: opened.driver.capabilities.finite,
        hasDVRClock: opened.dvrClock != nil, isHTTP: isHTTP,
        timelineCarried: retainedTimeline != nil, time: timeState.latest)
      let seeds = transport == .ts || (transport == .mmt && (!isHTTP || retainedTimeline != nil))
      let rawSeed: PendingRawDVRSeed?
      if transport == .mmt, case .history(let current) = dvr,
        let pending = pendingRawDVRSeed, pending.matches(current)
      {
        rawSeed = pending
      } else {
        rawSeed = nil
      }
      return (seeds ? retainedOrigin : nil, policy, rawSeed)
    }
    // Live DVR history retains TS or native TLV. The remote recording
    // cache indexes TS only; an MMT recording plays unbuffered on the
    // same input and capabilities report why.
    if transport == .mmt, let clock = opened.dvrClock, !clock.isTLV {
      throw InputFailure.unsupported
    }
    if transport == .ts, let clock = opened.dvrClock, clock.isTLV { throw InputFailure.unsupported }
    if transport == .mmt, remoteRecording != nil {
      lock.withLock { bufferingUnsupported = .mmtTransport }
    }
    try remoteRecording?.confirm(transport)
    return try NativeAnalysis(
      identity: opened.identity, transport: transport, service: service,
      origin: origin, policy: policy,
      dvrReader: (opened.driver as? DVRInput)?.recordingOriginReader,
      rawDVRSeed: rawSeed)
  }
  func shutdown() async { await remoteRecording?.close() }
  func capabilities(
    for opened: OpenedRawInput, format: KirinoInputInfo? = nil,
    time: KirinoRecordingTimeInfo? = nil
  )
    -> InputCapabilitySnapshot
  {
    lock.withLock {
      let primary =
        opened.isPrimary && opened.connection == connection
        && opened.id == primaryOpenID
      if case .history = dvr {
        return InputCapabilitySnapshot(
          sourceID: opened.sourceID, revision: 1, finite: false,
          reopenable: true, byteLength: nil, byteSeek: .unavailable, timeSeek: .unavailable,
          knownTimeRange: nil, identityEvidence: opened.identityEvidence, evidence: .unobserved,
          buffering: .active)
      }
      let raw = opened.driver.capabilities
      let responseValidated = primaryHTTP?.hasValidatedResponse ?? true
      if primary, let time, time.source.value == opened.sourceID.value,
        responseValidated || time.reason == KIRINO_TIME_SOURCE_CHANGED
      {
        timeState.update(time, sourceConsistent: !isLive && responseValidated)
      }
      if primary, let format,
        format.source.value == opened.sourceID.value
      {
        latestFormat = format
      }
      let observed = format ?? (primary ? latestFormat : nil)
      if primary, responseValidated, !isLive, time?.source.value != opened.sourceID.value,
        let observed, observed.source.value == opened.sourceID.value,
        observed.inner == KIRINO_INNER_MMT
      {
        timeState.continueMeasurement(timeSeekSupported: raw.finite && raw.seekable)
      }
      let recordingTime = primary && responseValidated ? timeState.latest : nil
      let timeSeek: CapabilityAvailability
      if let observed, observed.source.value == opened.sourceID.value,
        observed.state == KIRINO_INPUT_IDENTIFIED
      {
        switch observed.inner {
        case KIRINO_INNER_TS:
          timeSeek = raw.seekable && raw.finite ? .available : .unavailable
        case KIRINO_INNER_MMT:
          // MMT seeks a time from a byte position estimated over
          // the recording's observed span, so it needs that span.
          let span = recordingTime?.duration.map { $0.valid && $0.value > 0 } == true
          timeSeek =
            raw.seekable && raw.finite && (raw.length ?? 0) > 0 && span
            ? .available : .unavailable
        default:
          timeSeek = .unsupported
        }
      } else {
        timeSeek = .unknown
      }
      let commercialSkip: CapabilityAvailability
      if commercialDetectionUnavailable {
        commercialSkip = .unavailable
      } else if let observed, observed.source.value == opened.sourceID.value,
        observed.state == KIRINO_INPUT_IDENTIFIED
      {
        commercialSkip = Self.commercialSkipAvailability(
          finite: raw.finite, seekable: raw.seekable,
          length: raw.length, inner: observed.inner,
          timelineDiscontinuous: recordingTime?.mediaTimelineDiscontinuous == true)
      } else {
        commercialSkip = .unknown
      }
      let basis: InputCapabilityEvidence
      switch opened.driver.identityWitness {
      case .file: basis = .fileAttributes
      case .http: basis = raw.seekable ? .validatedHTTPRange : .httpResponse
      case .unobserved: basis = .unobserved
      }
      let revision = latestCapabilities?.revision ?? 0
      var next = InputCapabilitySnapshot(
        sourceID: opened.sourceID, revision: revision, finite: raw.finite,
        reopenable: true, byteLength: raw.length,
        byteSeek: raw.seekable ? .available : .unavailable,
        timeSeek: timeSeek, commercialSkip: commercialSkip,
        knownTimeRange: recordingTime?.knownSeekRange,
        identityEvidence: opened.identityEvidence,
        evidence: basis, recordingTime: recordingTime, recordingCache: recordingCache,
        buffering: bufferingAvailability)
      if next != latestCapabilities {
        next = InputCapabilitySnapshot(
          sourceID: next.sourceID, revision: revision + 1, finite: next.finite,
          reopenable: next.reopenable, byteLength: next.byteLength,
          byteSeek: next.byteSeek,
          timeSeek: next.timeSeek, commercialSkip: next.commercialSkip,
          knownTimeRange: next.knownTimeRange,
          identityEvidence: next.identityEvidence, evidence: next.evidence,
          recordingTime: next.recordingTime, recordingCache: next.recordingCache,
          buffering: next.buffering)
      }
      if primary { latestCapabilities = next }
      return next
    }
  }
}
