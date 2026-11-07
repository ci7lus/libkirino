// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct TrackSupply {
  enum Phase { case discovering, submitted, temporarilyMissing, drained }
  var phase = Phase.discovering
  var submittedEnd = CMTime.invalid
  var search: AcquisitionEpisode?
  var gatesClock: Bool { phase == .discovering || phase == .submitted }
  mutating func submit(until end: CMTime) {
    if !submittedEnd.isNumeric || CMTimeCompare(end, submittedEnd) > 0 { submittedEnd = end }
    if phase != .drained { phase = .submitted }
    search = nil
  }
}

struct AcquisitionEpisode {
  let firstByte: UInt64
  var active = Duration.zero
  var lastTick: ContinuousClock.Instant?
  var activeMilliseconds: UInt64 {
    let parts = active.components
    return UInt64(max(parts.seconds, 0)) * 1000
      + UInt64(max(parts.attoseconds, 0) / 1_000_000_000_000_000)
  }
  mutating func update(at now: ContinuousClock.Instant, acquiring: Bool) {
    if acquiring, let lastTick { active += lastTick.duration(to: now) }
    lastTick = acquiring ? now : nil
  }
}
