// SPDX-License-Identifier: MPL-2.0
import CoreMedia

public enum RecordingSeekMode: Sendable, Equatable { case exact, approximate }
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
  private enum Evidence {
    case local(anchor: Double, byte: Int64, bytesPerSecond: Double)
    case duration(Double)
  }
  private static func evidence(_ c: ApproximateSeekContext) -> Evidence? {
    let time = c.capabilities?.recordingTime
    if let scope = c.scope, let rate = c.rate, rate.scope == scope, let value = rate.value,
      value.byteDelta > 0, value.intervalMicroseconds > 0,
      time?.mediaTimelineDiscontinuous != true,
      let zero = c.origin.mediaOrigin ?? (time?.originObserved == true ? time?.observedStart : nil),
      zero.valid, zero.timescale > 0
    {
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
        let elapsed = CMTimeSubtract(anchor.pts.cmTime, zero.cmTime)
        let seconds = elapsed.seconds
        let rate = Double(value.byteDelta) / Double(value.intervalMicroseconds) * 1_000_000
        if elapsed.isNumeric, seconds.isFinite, rate.isFinite, rate > 0 {
          return .local(anchor: seconds, byte: anchor.offset, bytesPerSecond: rate)
        }
      }
    }
    if let duration = time?.duration, duration.valid, duration.timescale > 0,
      duration.value > 0, time?.confidence != .unknown
    {
      let seconds = duration.cmTime.seconds
      if seconds.isFinite, seconds > 0 { return .duration(seconds) }
    }
    return nil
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
    return evidence(c) == nil ? .unavailable(.approximationUnavailable) : .available
  }
  static func plan(toElapsed requested: PlaybackTime, context c: ApproximateSeekContext) throws
    -> ApproximateSeekPlan
  {
    guard requested.valid, requested.timescale > 0, requested.value >= 0, requested.epoch == 0
    else {
      throw PlaybackFailure.invalidValue
    }
    guard availability(c) == .available, let scope = c.scope,
      let length = c.capabilities?.byteLength, let evidence = evidence(c)
    else { throw PlaybackFailure.unsupported }
    if let duration = c.capabilities?.recordingTime?.duration,
      duration.valid, duration.value > 0, CMTimeCompare(requested.cmTime, duration.cmTime) >= 0
    {
      throw PlaybackFailure.invalidValue
    }
    let seconds = requested.cmTime.seconds
    let position: Double
    switch evidence {
    case .local(let anchor, let byte, let rate): position = Double(byte) + (seconds - anchor) * rate
    case .duration(let duration): position = (seconds / duration) * Double(length)
    }
    guard position.isFinite else { throw PlaybackFailure.invalidValue }
    let offset: UInt64
    if requested.value == 0 || position <= 0 {
      offset = 0
    } else if position >= Double(length - 1) {
      offset = length - 1
    } else {
      offset = UInt64(position.rounded(.down))
    }
    return .init(
      requested: requested, physicalOffset: offset, scope: scope,
      rateRevision: c.rate?.revision ?? 0,
      durationRevision: c.capabilities?.recordingTime?.revision ?? 0)
  }
}
