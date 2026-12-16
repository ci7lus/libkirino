// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct PositionScope: Sendable, Equatable {
  let source: PlaybackSourceID?
  let generation, epoch, nativeEpoch, trackRevision: UInt64
  let kind: PlaybackTrack.Kind?
}
struct PlaybackPositionTracker {
  private var scope: PositionScope?
  private var held: MediaSourceStamp?
  private(set) var current = PlaybackPositionSnapshot(
    sourceID: nil, generation: 0, epoch: 0,
    revision: 0, state: .idle, mediaTime: .invalid, elapsed: nil, recordingTime: nil,
    timeFraction: nil, bytePosition: nil, recordingStart: .unobserved,
    seekCapabilities: .init(
      elapsed: .unavailable(.notPrepared), byteFraction: .unavailable(.notPrepared),
      exactElapsed: .unavailable(.notPrepared)))
  mutating func update(
    clock: PlaybackTime, sample: MediaSourceStamp?, origin: RecordingStartInformation,
    capabilities: InputCapabilitySnapshot?, scope next: PositionScope, state: PlaybackState,
    elapsedSeek: PlaybackSeekCapability = .unavailable(.approximationUnavailable),
    recordingCacheByteRange: Range<UInt64>? = nil
  ) -> PlaybackPositionSnapshot {
    if scope != next {
      held = nil
      scope = next
    }
    let hasSource = next.source != nil && state != .idle
    let moving = hasSource && state != .preparing && state != .failed
    let media = moving && clock.valid ? clock : .invalid
    let caps = capabilities?.sourceID == next.source ? capabilities : nil
    let start = hasSource && origin.sourceID == next.source ? origin : .unobserved
    let time = caps?.recordingTime
    let zero = start.mediaOrigin ?? (time?.originObserved == true ? time?.observedStart : nil)
    let comparable = time?.mediaTimelineDiscontinuous != true
    var elapsed: PlaybackTime?
    if media.valid, let zero, zero.valid, comparable {
      let delta = CMTimeSubtract(media.cmTime, zero.cmTime)
      if delta.isNumeric && CMTimeCompare(delta, .zero) >= 0 {
        elapsed = PlaybackTime(delta, epoch: 0)
      }
    }
    var fraction: Double?
    if let elapsed, let duration = time?.duration, duration.valid, duration.value > 0 {
      let f = CMTimeGetSeconds(elapsed.cmTime) / CMTimeGetSeconds(duration.cmTime)
      if f.isFinite { fraction = min(1, max(0, f)) }
    }
    if moving, next.kind != nil, let sample, sample.sourceID == next.source?.value,
      sample.workerGeneration == next.generation, sample.nativeEpoch == next.nativeEpoch,
      sample.trackRevision == next.trackRevision, sample.offset >= 0, sample.pts.valid,
      media.valid, CMTimeCompare(sample.pts.cmTime, media.cmTime) <= 0
    {
      held = sample
    }
    if !moving || next.kind == nil { held = nil }
    let length = caps?.byteLength
    var byte: PlaybackBytePosition?
    if moving, state == .ended, let length, length > 0 {
      byte = .init(offset: length, length: length, fraction: 1, basis: .endOfInput)
    } else if moving, let held {
      let offset = UInt64(held.offset)
      let ratio = length.flatMap { $0 > 0 ? min(1, max(0, Double(offset) / Double($0))) : nil }
      let end = CMTimeAdd(held.pts.cmTime, held.duration.cmTime)
      let inSample =
        media.valid && held.duration.valid && end.isNumeric && CMTimeCompare(media.cmTime, end) < 0
      byte = .init(
        offset: offset, length: length, fraction: ratio, basis: inSample ? .sample : .heldSample)
    }
    func available(_ byte: Bool) -> PlaybackSeekCapability {
      guard hasSource, state != .preparing else { return .unavailable(.notPrepared) }
      guard let caps else { return .unavailable(.notPrepared) }
      guard caps.finite else { return .unavailable(.liveInput) }
      guard next.kind != nil else { return .unavailable(.outputsDisabled) }
      if byte {
        guard let length else { return .unavailable(.lengthUnknown) }
        guard length > 0 else { return .unavailable(.emptyInput) }
        guard length <= UInt64(Int64.max) else { return .unavailable(.unrepresentable) }
        return caps.byteSeek == .available ? .available : .unavailable(.byteSeekUnavailable)
      }
      guard let zero, zero.valid else { return .unavailable(.originUnknown) }
      guard comparable else { return .unavailable(.timeSeekUnavailable) }
      return caps.timeSeek == .available ? .available : .unavailable(.timeSeekUnavailable)
    }
    var value = PlaybackPositionSnapshot(
      sourceID: hasSource ? next.source : nil,
      generation: next.generation, epoch: next.epoch, revision: current.revision, state: state,
      mediaTime: media, elapsed: elapsed, recordingTime: time, timeFraction: fraction,
      bytePosition: byte, recordingCacheByteRange: moving ? recordingCacheByteRange : nil,
      recordingStart: start,
      seekCapabilities: .init(
        elapsed: elapsedSeek, byteFraction: available(true), exactElapsed: available(false)))
    value.knownTimeRange = caps?.knownTimeRange
    if value != current {
      value.revision &+= 1
      current = value
    }
    return current
  }
}
