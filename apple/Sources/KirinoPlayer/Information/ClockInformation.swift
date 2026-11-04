// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct MMTSourcePoint: Sendable, Equatable {
  /// Raw NTP timestamp with 32 bits each for whole and fractional seconds.
  public let ntpTimestamp: UInt64
  public let ticks: Int64
  public let timescale: UInt32
  init(_ v: KirinoMMTSourcePoint) {
    ntpTimestamp = v.ntp32_32
    ticks = v.ticks
    timescale = v.timescale
  }
}
public struct ClockInputRange: Sendable, Equatable {
  public let begin, end: UInt64
  init(_ v: KirinoClockInputRange) {
    begin = v.begin
    end = v.end
  }
}
public struct TSClockInterval: Sendable {
  public let begin, end: PlaybackTime
  public let firstPCROffset, lastPCROffset: UInt64
  public let pcrPID: UInt16
  init(_ v: KirinoTSClockIntervalView) {
    begin = PlaybackTime(v.begin)
    end = PlaybackTime(v.end)
    firstPCROffset = v.first_pcr_offset
    lastPCROffset = v.last_pcr_offset
    pcrPID = v.pcr_pid
  }
}
public struct MMTClockInterval: Sendable {
  public let service: ServiceTransport
  public let routeGeneration: UInt64
  public let begin, end: MMTSourcePoint
  public let firstEvidenceOffset, lastEvidenceOffset: UInt64
  init(_ v: KirinoMMTClockIntervalView, _ storage: InformationStorage?) {
    service = ServiceTransport(v.service, storage: storage)
    routeGeneration = v.route_generation
    begin = MMTSourcePoint(v.begin)
    end = MMTSourcePoint(v.end)
    firstEvidenceOffset = v.first_evidence_offset
    lastEvidenceOffset = v.last_evidence_offset
  }
}
public enum ClockIntervalDetail: Sendable {
  case unknown
  case ts(TSClockInterval)
  case mmt(MMTClockInterval)
}
public struct ObservedClockInterval: Sendable {
  public let id: UInt64
  public let observation: AcquisitionIdentity
  public let service: PlaybackServiceID
  public let detail: ClockIntervalDetail
  init(_ v: KirinoClockIntervalView, storage: InformationStorage? = nil) {
    id = v.id
    observation = AcquisitionIdentity(v.observation)
    service = PlaybackServiceID(v.service)
    switch v.kind {
    case KIRINO_TRANSPORT_TS: detail = .ts(TSClockInterval(v.value.ts))
    case KIRINO_TRANSPORT_MMT: detail = .mmt(MMTClockInterval(v.value.mmt, storage))
    default: detail = .unknown
    }
  }
}
public struct TSClockSource: Sendable {
  public let transportStreamID, serviceID, pid: UInt16
  public let rawPTS, ptsOffset: UInt64
  init(_ v: KirinoTSClockSourceView) {
    transportStreamID = v.transport_stream_id
    serviceID = v.service_id
    pid = v.pid
    rawPTS = v.raw_pts
    ptsOffset = v.pts_offset
  }
}
public struct MMTMappingReceipt: Sendable, Equatable {
  public let range: ClockInputRange
  public let sourcePacketID: UInt16
  public let tableVersion: UInt8
  init(_ v: KirinoMMTMappingReceiptView) {
    range = ClockInputRange(v.range)
    sourcePacketID = v.source_packet_id
    tableVersion = v.table_version
  }
}
public struct MMTMappingReceipts: Sendable, Equatable {
  public let timestamp, extendedTimestamp: MMTMappingReceipt
  init(_ v: KirinoMMTMappingReceiptsView) {
    timestamp = MMTMappingReceipt(v.timestamp)
    extendedTimestamp = MMTMappingReceipt(v.extended_timestamp)
  }
}
public struct MMTClockSource: Sendable {
  public let track: TrackTransport
  public let pts, dts: MMTSourcePoint
  public let inputRange, mpuHead: ClockInputRange
  public let usedReceipts: MMTMappingReceipts?
  public let supportingReceipts: MMTMappingReceipts?
  public let leapIndicator: UInt8
  public let appliedLeapCorrection: Int64
  public let mpuSequence: UInt32
  public let accessUnitIndex, configurationRevision: UInt64
  public let ordinalQualified, initialMediaHead: Bool
  init(_ v: KirinoMMTClockSourceView, _ storage: InformationStorage?) {
    track = TrackTransport(v.track, storage: storage)
    pts = MMTSourcePoint(v.pts)
    dts = MMTSourcePoint(v.dts)
    inputRange = ClockInputRange(v.input_range)
    mpuHead = ClockInputRange(v.mpu_head)
    usedReceipts =
      v.has_used_receipts ? v.used_receipts.map { MMTMappingReceipts($0.pointee) } : nil
    supportingReceipts = v.supporting_receipts.map { MMTMappingReceipts($0.pointee) }
    leapIndicator = v.leap_indicator
    appliedLeapCorrection = v.applied_leap_correction
    mpuSequence = v.mpu_sequence
    accessUnitIndex = v.access_unit_index
    configurationRevision = v.configuration_revision
    ordinalQualified = v.ordinal_qualified
    initialMediaHead = v.initial_media_head
  }
}
public enum ClockSourceDetail: Sendable {
  case unknown
  case ts(TSClockSource)
  case mmt(MMTClockSource)
}
public struct ObservedClockPoint: Sendable {
  public let observation: AcquisitionIdentity
  public let mediaObservation: AcquisitionIdentity?
  public let mediaConfigurationRevision: UInt64?
  public let service: PlaybackServiceID
  public let track: PlaybackTrackID
  public let intervalID, physicalOffset, acquisitionSequence: UInt64
  public let time, utcLower, utcUpper: PlaybackTime
  public let state: ProgramProjectionState
  public let reason: ProgramProjectionReason
  public let detail: ClockSourceDetail
  init(_ v: KirinoClockPointView, storage: InformationStorage? = nil) {
    observation = AcquisitionIdentity(v.observation)
    mediaObservation = v.has_media_binding ? AcquisitionIdentity(v.media_observation) : nil
    mediaConfigurationRevision = v.has_media_binding ? v.media_configuration_revision : nil
    service = PlaybackServiceID(v.service)
    track = PlaybackTrackID(v.track)
    intervalID = v.interval_id
    physicalOffset = v.physical_offset
    acquisitionSequence = v.acquisition_sequence
    time = PlaybackTime(v.stamp.time)
    utcLower = PlaybackTime(v.utc_lower)
    utcUpper = PlaybackTime(v.utc_upper)
    state = ProgramProjectionState(rawValue: v.state.rawValue) ?? .unknown
    reason = ProgramProjectionReason(rawValue: v.reason.rawValue) ?? .noEvidence
    switch v.kind {
    case KIRINO_TRANSPORT_TS: detail = .ts(TSClockSource(v.value.ts))
    case KIRINO_TRANSPORT_MMT: detail = .mmt(MMTClockSource(v.value.mmt, storage))
    default: detail = .unknown
    }
  }
}
public final class ClockInformationSnapshot: Sendable {
  public let observation: AcquisitionIdentity?
  public let revision: UInt64
  public let state: InformationState
  public let reasons: UInt32
  public let originObserved: Bool
  public let recordingStart: RecordingStartInformation
  public let intervals: [ObservedClockInterval]
  public let anchors: [BroadcastClockWitness]
  public let points: [ObservedClockPoint]
  private let storage: InformationStorage?
  init(
    observation: AcquisitionIdentity?, revision: UInt64 = 0, state: InformationState,
    reasons: UInt32 = 0, originObserved: Bool = false,
    recordingStart: RecordingStartInformation = .unobserved,
    intervals: [ObservedClockInterval] = [], anchors: [BroadcastClockWitness] = [],
    points: [ObservedClockPoint] = [], storage: InformationStorage? = nil
  ) {
    self.observation = observation
    self.revision = revision
    self.state = state
    self.reasons = reasons
    self.originObserved = originObserved
    self.recordingStart = recordingStart
    self.intervals = intervals
    self.anchors = anchors
    self.points = points
    self.storage = storage
  }
}
extension InformationExecutor {
  func convertClock(_ result: AnalysisResult) -> ClockInformationSnapshot {
    if let cachedClock { return cachedClock }
    let availability: InformationState =
      result.unsupported.contains(.clockMapping)
      ? .unsupported : result.omitted.contains(.clockMapping) ? .limited : .unobserved
    guard let handle = result.handle, let view = kirino_analysis_result_view(handle)?.pointee,
      let clock = view.clock, let v = kirino_clock_snapshot_view(clock)?.pointee
    else { return .init(observation: result.observation, state: availability) }
    var plan = InformationCopyPlan()
    plan.content(ObservedClockInterval.self, count: v.interval_count)
    plan.content(BroadcastClockWitness.self, count: v.anchor_count)
    plan.content(ObservedClockPoint.self, count: v.point_count)
    plan.transport(v.recording_origin.transport)
    for item in buffer(v.intervals, v.interval_count) { plan.clock(item) }
    for item in buffer(v.anchors, v.anchor_count) { plan.clock(item) }
    for item in buffer(v.points, v.point_count) { plan.clock(item) }
    let bytes = plan.bytes
    var raw: OpaquePointer?
    guard kirino_analysis_result_reserve_copied_bytes(handle, bytes, &raw) == KIRINO_OK, let raw
    else {
      return .init(observation: result.observation, revision: v.revision, state: .limited)
    }
    let storage = InformationStorage(adopting: raw)
    let value = ClockInformationSnapshot(
      observation: AcquisitionIdentity(v.observation), revision: v.revision,
      state: InformationState(v.acquisition), reasons: v.acquisition.reasons,
      originObserved: v.origin_observed,
      recordingStart: RecordingStartInformation(v.recording_origin, storage: storage),
      intervals: buffer(v.intervals, v.interval_count).map {
        ObservedClockInterval($0, storage: storage)
      },
      anchors: buffer(v.anchors, v.anchor_count).map {
        BroadcastClockWitness($0, storage: storage)
      },
      points: buffer(v.points, v.point_count).map { ObservedClockPoint($0, storage: storage) },
      storage: storage)
    cachedClock = value
    return value
  }
}
