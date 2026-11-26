// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

public enum RecordingSeekMode: Sendable, Equatable {
  case exact
  /// Uses the recording cache when it covers the requested time, or seeks to an estimated byte offset.
  case approximate
}
struct ApproximateSeekContext: Sendable {
  var scope: RecordingSeekScope?
  var state: PlaybackState
  var seekInFlight: Bool
  var capabilities: InputCapabilitySnapshot?
  var origin: RecordingStartInformation
  var anchor: MediaSourceStamp?
  var rate: RecordingSeekRate?
}
struct ApproximateSeekPlan: Sendable {
  let requested: PlaybackTime
  let physicalOffset: UInt64
  let scope: RecordingSeekScope
  let rateRevision: UInt64
  let durationRevision: UInt64
}
enum ApproximateSeekPlanner {
  private static func evidence(_ c: ApproximateSeekContext) -> KirinoRecordingSeekEvidence {
    var evidence = KirinoRecordingSeekEvidence()
    evidence.byte_length = c.capabilities?.byteLength ?? 0
    let time = c.capabilities?.recordingTime
    evidence.duration = time?.duration?.native ?? .init()
    switch time?.confidence {
    case .estimated: evidence.duration_confidence = KIRINO_DURATION_ESTIMATED
    case .confirmed: evidence.duration_confidence = KIRINO_DURATION_CONFIRMED
    default: evidence.duration_confidence = KIRINO_DURATION_UNKNOWN
    }
    evidence.timeline_discontinuous = time?.mediaTimelineDiscontinuous == true
    let zero = c.origin.mediaOrigin ?? (time?.originObserved == true ? time?.observedStart : nil)
    evidence.origin = zero?.native ?? .init()
    if let scope = c.scope, let rate = c.rate, rate.scope == scope, let value = rate.value {
      var anchor = value.anchor
      if let sample = c.anchor, sample.sourceID == scope.observation.source.value,
        sample.observationEpoch == scope.observation.acquisitionEpoch,
        sample.workerGeneration == scope.generation, sample.nativeEpoch == scope.nativeEpoch,
        sample.trackRevision == scope.mediaRevision, sample.offset >= 0,
        sample.pts.valid, sample.pts.timescale > 0, sample.pts.epoch == scope.nativeEpoch
      {
        anchor = .init(pts: sample.pts, offset: sample.offset)
      }
      if let anchor, anchor.pts.epoch == scope.nativeEpoch {
        evidence.anchor_pts = anchor.pts.native
        evidence.anchor_offset = anchor.offset
        evidence.byte_delta = value.byteDelta
        evidence.interval_us = value.intervalMicroseconds
      }
    }
    return evidence
  }
  static func availability(_ c: ApproximateSeekContext) -> PlaybackSeekCapability {
    availability(
      state: c.state, seekInFlight: c.seekInFlight, capabilities: c.capabilities, context: { c })
  }
  static func availability(
    state: PlaybackState, seekInFlight: Bool,
    capabilities: InputCapabilitySnapshot?,
    context: () -> ApproximateSeekContext
  ) -> PlaybackSeekCapability {
    switch state {
    case .ready, .playing, .paused, .buffering, .ended: break
    case .preparing where seekInFlight: break
    default: return .unavailable(.notPrepared)
    }
    guard let caps = capabilities else { return .unavailable(.notPrepared) }
    guard caps.finite else { return .unavailable(.liveInput) }
    let c = context()
    guard let scope = c.scope, scope.track.value != 0,
      scope.observation.source == caps.sourceID
    else { return .unavailable(.outputsDisabled) }
    guard let length = caps.byteLength else { return .unavailable(.lengthUnknown) }
    guard length > 0 else { return .unavailable(.emptyInput) }
    guard length <= UInt64(Int64.max) else { return .unavailable(.unrepresentable) }
    guard caps.byteSeek == .available else { return .unavailable(.byteSeekUnavailable) }
    var evidence = evidence(c)
    return kirino_recording_seek_available(&evidence)
      ? .available : .unavailable(.approximationUnavailable)
  }
  static func plan(toElapsed requested: PlaybackTime, context c: ApproximateSeekContext) throws
    -> ApproximateSeekPlan
  {
    let planned = try nativePlan(toElapsed: requested, backoff: nil, context: c)
    guard let scope = c.scope else { throw PlaybackFailure.unsupported }
    return .init(
      requested: requested, physicalOffset: planned.offset, scope: scope,
      rateRevision: c.rate?.revision ?? 0,
      durationRevision: c.capabilities?.recordingTime?.revision ?? 0)
  }
  /// The byte of an elapsed time and the byte rate that placed it.
  static func byteEstimate(atElapsed seconds: Double, context c: ApproximateSeekContext) -> (
    byte: UInt64, bytesPerSecond: Double
  )? {
    var evidence = evidence(c)
    var estimate = KirinoRecordingByteEstimate()
    guard kirino_recording_seek_estimate(&evidence, seconds, &estimate) == KIRINO_OK else {
      return nil
    }
    return (estimate.offset, estimate.bytes_per_second)
  }
  /// A media-time seek without a time lookup (MMT): the byte position
  /// estimated `backoff` before the time, and the bytes estimated from there
  /// to `backoff` after it, which bound the read that trims to the time.
  static func estimatedStart(
    toElapsed requested: PlaybackTime, backoff: PlaybackTime,
    context c: ApproximateSeekContext
  ) throws -> (offset: UInt64, readAllowance: UInt64) {
    let planned = try nativePlan(toElapsed: requested, backoff: backoff, context: c)
    return (planned.offset, planned.read_allowance)
  }
  private static func nativePlan(
    toElapsed requested: PlaybackTime, backoff: PlaybackTime?,
    context c: ApproximateSeekContext
  ) throws -> KirinoRecordingSeekPlan {
    guard requested.valid, requested.timescale > 0, requested.value >= 0, requested.epoch == 0,
      backoff?.valid != false
    else { throw PlaybackFailure.invalidValue }
    guard availability(c) == .available else { throw PlaybackFailure.unsupported }
    var evidence = evidence(c)
    var plan = KirinoRecordingSeekPlan()
    let status: KirinoStatus
    if var backoff = backoff?.native {
      status = kirino_recording_seek_plan(&evidence, requested.native, &backoff, &plan)
    } else {
      status = kirino_recording_seek_plan(&evidence, requested.native, nil, &plan)
    }
    guard status == KIRINO_OK else {
      throw status == KIRINO_UNSUPPORTED ? PlaybackFailure.unsupported : .invalidValue
    }
    return plan
  }
}
