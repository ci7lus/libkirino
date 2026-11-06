// SPDX-License-Identifier: MPL-2.0
struct AssumedContinuityPolicy: Equatable {
  let enabled: Bool
  let elapsedLimit: PlaybackTime?
  static let disabled = AssumedContinuityPolicy(enabled: false, elapsedLimit: nil)
  static func make(
    transport: MediaTransport, isLive: Bool, isDVR: Bool, finite: Bool, hasDVRClock: Bool,
    isHTTP: Bool, timelineCarried: Bool = false,
    time: RecordingTimeInformation?
  ) -> AssumedContinuityPolicy {
    // An HTTP MMT seek opens a new demux, which shares the head's media
    // timeline only when it continues the carried one.
    let supported = transport == .ts || (transport == .mmt && (!isHTTP || timelineCarried))
    let enabled =
      supported && !isLive && !isDVR && finite && !hasDVRClock
      && time?.mediaTimelineDiscontinuous != true
    return AssumedContinuityPolicy(enabled: enabled, elapsedLimit: time?.duration)
  }
}
