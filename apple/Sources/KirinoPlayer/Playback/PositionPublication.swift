// SPDX-License-Identifier: MPL-2.0
import Foundation

struct PositionPublication {
  private(set) var current: PlaybackPositionSnapshot?
  private var instant: ContinuousClock.Instant?
  private func second(_ time: PlaybackTime?) -> Int64? {
    guard let time, time.valid, time.value >= 0, time.timescale > 0 else { return nil }
    return time.value / Int64(time.timescale)
  }
  mutating func consider(
    _ value: PlaybackPositionSnapshot, now: ContinuousClock.Instant,
    immediate: Bool = false
  ) -> PlaybackPositionSnapshot? {
    if let old = current {
      guard !SemanticInformation.equal(.progress(old), .progress(value)) else { return nil }
      let discrete =
        old.sourceID != value.sourceID || old.generation != value.generation
        || old.epoch != value.epoch || old.state != value.state
        || old.mediaTime.valid != value.mediaTime.valid
        || (old.elapsed == nil) != (value.elapsed == nil)
        || old.recordingTime.map(RecordingTimeValue.init)
          != value.recordingTime.map(RecordingTimeValue.init)
        || RecordingStartValue(old.recordingStart) != RecordingStartValue(value.recordingStart)
        || old.seekCapabilities != value.seekCapabilities
        || old.bytePosition?.length != value.bytePosition?.length
        || (old.bytePosition == nil) != (value.bytePosition == nil)
        || (old.recordingCacheByteRange == nil) != (value.recordingCacheByteRange == nil)
        || (value.state != .playing && old.recordingCacheByteRange != value.recordingCacheByteRange)
      let tick: Bool
      if let second = second(value.elapsed) {
        tick = second != self.second(old.elapsed)
      } else {
        tick = instant.map { now - $0 >= .seconds(1) } ?? true
      }
      guard immediate || discrete || tick else { return nil }
    }
    current = value
    instant = now
    return value
  }
}
