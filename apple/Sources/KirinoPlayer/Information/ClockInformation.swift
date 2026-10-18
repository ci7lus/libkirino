// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

public struct ObservedClockInterval: Sendable {
  public let id: UInt64
  public let observation: AcquisitionIdentity
  public let service: PlaybackServiceID
  public let begin, end: PlaybackTime
  public let firstPCROffset, lastPCROffset: UInt64
  public let tsPCRPID: UInt16
  init(_ v: KirinoClockIntervalView) {
    id = v.id
    observation = AcquisitionIdentity(v.observation)
    service = PlaybackServiceID(v.service)
    begin = PlaybackTime(v.begin)
    end = PlaybackTime(v.end)
    firstPCROffset = v.first_pcr_offset
    lastPCROffset = v.last_pcr_offset
    tsPCRPID = v.ts_pcr_pid
  }
}
// Observed PES positions are not receipts of displayed or rendered media.
public struct ObservedClockPoint: Sendable {
  public let observation: AcquisitionIdentity
  public let service: PlaybackServiceID
  public let track: PlaybackTrackID
  public let intervalID, physicalOffset, acquisitionSequence: UInt64
  public let time, utcLower, utcUpper: PlaybackTime
  public let state: ProgramProjectionState
  public let reason: ProgramProjectionReason
  init(_ v: KirinoClockPointView) {
    observation = AcquisitionIdentity(v.observation)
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
  }
}
public final class ClockInformationSnapshot: Sendable {
  public let observation: AcquisitionIdentity?
  public let revision: UInt64
  public let state: InformationState
  public let reasons: UInt32
  public let originObserved: Bool
  public let recordingStartUTCLower, recordingStartUTCUpper: PlaybackTime?
  public let intervals: [ObservedClockInterval]
  public let anchors: [BroadcastClockWitness]
  public let points: [ObservedClockPoint]
  private let storage: InformationStorage?
  init(
    observation: AcquisitionIdentity?, revision: UInt64 = 0, state: InformationState,
    reasons: UInt32 = 0, originObserved: Bool = false,
    recordingStartUTCLower: PlaybackTime? = nil, recordingStartUTCUpper: PlaybackTime? = nil,
    intervals: [ObservedClockInterval] = [], anchors: [BroadcastClockWitness] = [],
    points: [ObservedClockPoint] = [], storage: InformationStorage? = nil
  ) {
    self.observation = observation
    self.revision = revision
    self.state = state
    self.reasons = reasons
    self.originObserved = originObserved
    self.recordingStartUTCLower = recordingStartUTCLower
    self.recordingStartUTCUpper = recordingStartUTCUpper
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
    let bytes =
      4096 + v.interval_count * (MemoryLayout<ObservedClockInterval>.stride * 3 + 128) + v
      .anchor_count * (MemoryLayout<BroadcastClockWitness>.stride * 3 + 128) + v.point_count
      * (MemoryLayout<ObservedClockPoint>.stride * 3 + 128)
    var raw: OpaquePointer?
    guard kirino_analysis_result_reserve_copied_bytes(handle, bytes, &raw) == KIRINO_OK, let raw
    else {
      return .init(observation: result.observation, revision: v.revision, state: .limited)
    }
    let value = ClockInformationSnapshot(
      observation: AcquisitionIdentity(v.observation), revision: v.revision,
      state: InformationState(v.acquisition), reasons: v.acquisition.reasons,
      originObserved: v.origin_observed,
      recordingStartUTCLower: v.recording_start_utc_lower.valid
        ? PlaybackTime(v.recording_start_utc_lower) : nil,
      recordingStartUTCUpper: v.recording_start_utc_upper.valid
        ? PlaybackTime(v.recording_start_utc_upper) : nil,
      intervals: buffer(v.intervals, v.interval_count).map(ObservedClockInterval.init),
      anchors: buffer(v.anchors, v.anchor_count).map(BroadcastClockWitness.init),
      points: buffer(v.points, v.point_count).map(ObservedClockPoint.init),
      storage: InformationStorage(adopting: raw))
    cachedClock = value
    return value
  }
}
