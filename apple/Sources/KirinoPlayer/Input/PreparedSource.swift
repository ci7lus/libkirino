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
public struct InputCapabilitySnapshot: Sendable, Equatable {
  public let sourceID: PlaybackSourceID
  public let revision: UInt64
  public let finite: Bool
  public let reopenable: Bool
  public let byteLength: UInt64?
  public let byteSeek: CapabilityAvailability
  public let timeSeek: CapabilityAvailability
  public let knownTimeRange: SeekTimeRange?
  public let identityEvidence: InputIdentityEvidence
  public let evidence: InputCapabilityEvidence
  public let recordingTime: RecordingTimeInformation?
  public let recordingCache: RecordingCacheState
  init(
    sourceID: PlaybackSourceID, revision: UInt64, finite: Bool, reopenable: Bool,
    byteLength: UInt64?, byteSeek: CapabilityAvailability, timeSeek: CapabilityAvailability,
    knownTimeRange: SeekTimeRange?, identityEvidence: InputIdentityEvidence,
    evidence: InputCapabilityEvidence, recordingTime: RecordingTimeInformation? = nil,
    recordingCache: RecordingCacheState = .inactive
  ) {
    self.sourceID = sourceID
    self.revision = revision
    self.finite = finite
    self.reopenable = reopenable
    self.byteLength = byteLength
    self.byteSeek = byteSeek
    self.timeSeek = timeSeek
    self.knownTimeRange = knownTimeRange
    self.identityEvidence = identityEvidence
    self.evidence = evidence
    self.recordingTime = recordingTime
    self.recordingCache = recordingCache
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
  let initialObservation: AcquisitionIdentity
  init(
    identity: SourceIdentity, serviceID: UInt16?, observeClock: Bool = true,
    origin: NativeRecordingOrigin? = nil
  ) throws {
    var config = KirinoAnalysisConfig()
    config.identity = identity.handle
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    config.service_id = serviceID ?? 0
    config.observe_clock = observeClock
    var result: OpaquePointer?
    let status = kirino_analysis_create(&config, &result)
    guard status == KIRINO_OK, let result else { throw InputFailure.noMemory }
    handle = result
    if let origin {
      let seeded = kirino_analysis_seed_recording_origin(result, origin.handle)
      guard seeded == KIRINO_OK else {
        kirino_analysis_destroy(result)
        throw InputFailure.invalidRequest
      }
    }
    var summary = KirinoAcquisitionSummary()
    kirino_analysis_query(result, &summary)
    initialObservation = AcquisitionIdentity(summary.observation)
  }
  var recordingOrigin: NativeRecordingOrigin? { NativeRecordingOrigin(analysis: handle) }
  func seed(_ origin: NativeRecordingOrigin?) throws {
    guard let origin else { return }
    guard kirino_analysis_seed_recording_origin(handle, origin.handle) == KIRINO_OK else {
      throw InputFailure.invalidRequest
    }
  }
  deinit { kirino_analysis_destroy(handle) }
}
struct OpenedInput: Sendable {
  let driver: any InputDriver
  let identity: SourceIdentity
  let analysis: NativeAnalysis
  let identityEvidence: InputIdentityEvidence
  let connection: UInt64
  let isPrimary: Bool
  var dvrClock: DVRClockBinding? = nil
  var sourceID: PlaybackSourceID { identity.id }
  var observation: AcquisitionIdentity { analysis.initialObservation }
}
final class PreparedSource: @unchecked Sendable {
  let source: PlaybackSource
  private let connectionTimeout: TimeInterval
  private let capacity: Int
  private let sharedLive: LiveInputSession?
  private let remoteRecording: RemoteRecordingInput?
  private let dvr: DVRPlaybackSource?
  private var dvrActive = false
  private let serviceID: UInt16?
  private let lock = NSLock()
  private var identity: SourceIdentity
  private var connection: UInt64 = 0
  private var latestCapabilities: InputCapabilitySnapshot?
  private var latestFormat: KirinoInputInfo?
  private var retainedOrigin: NativeRecordingOrigin?
  private var latestTime: RecordingTimeInformation?
  private var baseline: InputWitness?
  private var recordingCache = RecordingCacheState.inactive
  init(
    _ source: PlaybackSource, serviceID: UInt16? = nil, capacity: Int = 65536,
    buffering: DVRConfiguration? = nil, connectionTimeout: TimeInterval = 60
  ) throws {
    self.connectionTimeout = connectionTimeout
    sharedLive = nil
    dvr = nil
    self.source = source
    self.capacity = capacity
    self.serviceID = serviceID
    let identity = try SourceIdentity()
    self.identity = identity
    if case .http(let request) = source, request.kind == .recording,
      let buffering, buffering.buffers.pastBufferBytes > 0
    {
      remoteRecording = try RemoteRecordingInput(
        request: request, identity: identity,
        configuration: buffering, capacity: capacity, serviceID: serviceID,
        connectionTimeout: connectionTimeout)
    } else {
      remoteRecording = nil
    }
  }
  init(sharedLive: LiveInputSession, serviceID: UInt16? = nil) throws {
    connectionTimeout = 60
    source = .http(sharedLive.request)
    remoteRecording = nil
    dvr = nil
    self.sharedLive = sharedLive
    capacity = 0
    self.serviceID = serviceID
    identity = try SourceIdentity()
  }
  init(dvr: DVRPlaybackSource) {
    connectionTimeout = 60
    self.dvr = dvr
    remoteRecording = nil
    dvrActive = true
    sharedLive = dvr.input
    source = .http(dvr.input.request)
    capacity = 0
    serviceID = dvr.clock.native.ts_service_id
    identity = dvr.scope.identity
  }
  var isDVR: Bool { lock.withLock { dvrActive } }
  func associatedDVR() async -> DVRSession? {
    if let currentDVR { return currentDVR.owner }
    return await sharedLive?.registeredDVR()
  }
  var currentDVR: DVRPlaybackSource? { lock.withLock { dvrActive ? dvr : nil } }
  var receptionScope: DVRReceptionScope? {
    lock.withLock {
      if dvrActive { return dvr?.reception }
      return sharedLive != nil && connection > 0
        ? DVRReceptionScope(receptionID: connection, connectionRevision: connection) : nil
    }
  }
  var isLive: Bool {
    if case .http(let request) = source { return request.kind == .live }
    return false
  }
  var sourceID: PlaybackSourceID { lock.withLock { identity.id } }
  func adoptRecordingOrigin(_ origin: NativeRecordingOrigin, connection expected: UInt64) -> Bool {
    lock.withLock {
      guard expected == connection, origin.information.sourceID == identity.id,
        retainedOrigin == nil || origin.information.revision >= retainedOrigin!.information.revision
      else { return false }
      retainedOrigin = origin
      return true
    }
  }
  var recordingStart: RecordingStartInformation {
    lock.withLock { retainedOrigin?.information ?? .unobserved }
  }
  func open(purpose: OpenPurpose, seek: RecordingSeekTarget? = nil) async throws -> OpenedInput {
    guard !Task.isCancelled else { throw InputFailure.cancelled }
    if let playback = currentDVR {
      if purpose == .liveReconnect {
        try await playback.owner.prepareLiveReturn()
        guard !Task.isCancelled else { throw InputFailure.cancelled }
        lock.withLock { dvrActive = false }
      } else {
        guard purpose == .dvrPlayback else { throw InputFailure.unsupported }
        let opened = try playback.open()
        lock.withLock { connection = opened.connection }
        return opened
      }
    }
    if let sharedLive {
      let lease = try await sharedLive.attach(.livePlayback)
      do {
        let analysis = try NativeAnalysis(identity: lease.identity, serviceID: serviceID)
        lock.withLock {
          identity = lease.identity
          connection = lease.connectionRevision
          latestFormat = nil
          latestTime = nil
        }
        return OpenedInput(
          driver: lease.driver, identity: lease.identity, analysis: analysis,
          identityEvidence: lease.driver.identityWitness.evidence,
          connection: lease.connectionRevision, isPrimary: true)
      } catch {
        lease.driver.cancel()
        await lease.driver.join()
        throw error
      }
    }
    if let remoteRecording, purpose != .durationProbe {
      let opened: OpenedInput
      if purpose == .recordingSeek, case .mediaTime(let seekTo) = seek,
        case .hit(let hit, _) = try await remoteRecording.makeReader(at: seekTo)
      {
        opened = hit
        lock.withLock { recordingCache = .hit }
      } else {
        opened = try await remoteRecording.openFresh()
        lock.withLock { recordingCache = purpose == .recordingSeek ? .miss : .inactive }
      }
      try opened.analysis.seed(lock.withLock { retainedOrigin })
      lock.withLock {
        connection = opened.connection
        if baseline == nil { baseline = opened.driver.identityWitness }
      }
      return opened
    }
    let owner = try lock.withLock { () throws -> (SourceIdentity, UInt64, InputWitness?) in
      guard connection < UInt64.max else { throw InputFailure.noMemory }
      if purpose == .liveReconnect {
        guard isLive else { throw InputFailure.invalidRequest }
        identity = try SourceIdentity()
        retainedOrigin = nil
      }
      if purpose == .recordingSeek || purpose == .durationProbe {
        guard !isLive, let baseline else { throw InputFailure.unsupported }
        if case .http(let witness) = baseline, !witness.rangeValidated {
          throw InputFailure.unsupported
        }
      }
      if purpose == .durationProbe {
        guard baseline?.evidence.confidence == .verified else {
          throw InputFailure.unsupported
        }
      } else {
        connection += 1
        latestFormat = nil
        latestTime = nil
      }
      return (identity, connection, isLive ? nil : baseline)
    }
    let driver: any InputDriver
    switch source {
    case .file(let url): driver = FileInput(url: url)
    case .http(let request):
      let expected: HTTPIdentityWitness?
      if case .http(let witness) = owner.2 { expected = witness } else { expected = nil }
      driver = HTTPInput(
        request: request, capacity: capacity, expected: expected,
        connectionTimeout: connectionTimeout)
    }
    do {
      _ = try await driver.open()
      guard !Task.isCancelled else { throw InputFailure.cancelled }
      let witness = driver.identityWitness
      try owner.2?.validate(reopening: witness)
      let evidence: InputIdentityEvidence
      if let previous = owner.2, previous.evidence.confidence == .uncertain {
        evidence = previous.evidence
      } else {
        evidence = witness.evidence
      }
      let analysis = try NativeAnalysis(
        identity: owner.0, serviceID: serviceID, observeClock: purpose != .durationProbe,
        origin: purpose == .durationProbe ? nil : lock.withLock { retainedOrigin })
      try lock.withLock {
        guard owner.1 == connection else { throw InputFailure.cancelled }
        if baseline == nil, !isLive { baseline = witness }
      }
      return OpenedInput(
        driver: driver, identity: owner.0, analysis: analysis,
        identityEvidence: evidence, connection: owner.1,
        isPrimary: purpose != .durationProbe)
    } catch {
      driver.cancel()
      await driver.join()
      throw error
    }
  }
  func shutdown() async { await remoteRecording?.close() }
  func capabilities(
    for opened: OpenedInput, format: KirinoInputInfo? = nil,
    time: KirinoRecordingTimeInfo? = nil
  )
    -> InputCapabilitySnapshot
  {
    lock.withLock {
      let primary = opened.isPrimary && opened.connection == connection
      if dvrActive {
        return InputCapabilitySnapshot(
          sourceID: opened.sourceID, revision: 1, finite: false,
          reopenable: true, byteLength: nil, byteSeek: .unavailable, timeSeek: .unavailable,
          knownTimeRange: nil, identityEvidence: opened.identityEvidence, evidence: .unobserved)
      }
      let raw = opened.driver.capabilities
      if primary, let time, time.source.value == opened.sourceID.value,
        latestTime?.revision != time.revision || latestTime?.sourceID != opened.sourceID
      {
        latestTime = RecordingTimeInformation(time)
      }
      let recordingTime = primary ? latestTime : nil
      if primary, let format,
        format.source.value == opened.sourceID.value
      {
        latestFormat = format
      }
      let observed = format ?? (primary ? latestFormat : nil)
      let timeSeek: CapabilityAvailability
      if let observed, observed.source.value == opened.sourceID.value,
        observed.state == KIRINO_INPUT_IDENTIFIED
      {
        timeSeek =
          observed.inner == KIRINO_INNER_TS
          ? (raw.seekable && raw.finite ? .available : .unavailable) : .unsupported
      } else {
        timeSeek = .unknown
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
        timeSeek: timeSeek, knownTimeRange: recordingTime?.knownSeekRange,
        identityEvidence: opened.identityEvidence,
        evidence: basis, recordingTime: recordingTime, recordingCache: recordingCache)
      if next != latestCapabilities {
        next = InputCapabilitySnapshot(
          sourceID: next.sourceID, revision: revision + 1, finite: next.finite,
          reopenable: next.reopenable, byteLength: next.byteLength,
          byteSeek: next.byteSeek,
          timeSeek: next.timeSeek, knownTimeRange: next.knownTimeRange,
          identityEvidence: next.identityEvidence, evidence: next.evidence,
          recordingTime: next.recordingTime, recordingCache: next.recordingCache)
      }
      if primary { latestCapabilities = next }
      return next
    }
  }
}
