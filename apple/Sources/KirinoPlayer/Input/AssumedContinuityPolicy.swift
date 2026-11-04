// SPDX-License-Identifier: MPL-2.0
struct AssumedContinuityPolicy: Equatable {
  let enabled: Bool
  let elapsedLimit: PlaybackTime?
  static let disabled = AssumedContinuityPolicy(enabled: false, elapsedLimit: nil)
  static func make(
    transport: MediaTransport, isLive: Bool, isDVR: Bool, finite: Bool, hasDVRClock: Bool,
    isHTTP: Bool, time: RecordingTimeInformation?
  ) -> AssumedContinuityPolicy {
    let supported = transport == .ts || (transport == .mmt && !isHTTP)
    let enabled =
      supported && !isLive && !isDVR && finite && !hasDVRClock
      && time?.mediaTimelineDiscontinuous != true
    return AssumedContinuityPolicy(enabled: enabled, elapsedLimit: time?.duration)
  }
}
