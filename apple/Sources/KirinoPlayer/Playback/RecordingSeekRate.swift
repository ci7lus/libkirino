// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

struct RecordingSeekScope: Sendable, Equatable {
  let observation: AcquisitionIdentity
  let nativeEpoch: UInt64
  let serviceID: UInt16
  let track: PlaybackTrackID
  let mediaRevision: UInt64
  let generation: UInt64
}
struct RecordingSeekRate: Sendable, Equatable {
  struct Anchor: Sendable, Equatable {
    let pts: PlaybackTime
    let offset: Int64
  }
  struct Value: Sendable, Equatable {
    let byteDelta: UInt64
    let intervalMicroseconds: UInt64
    let anchor: Anchor?
  }
  let scope: RecordingSeekScope
  let revision: UInt64
  let value: Value?
  init(_ native: KirinoAppleSeekRateInfo, generation: UInt64) {
    scope = RecordingSeekScope(
      observation: AcquisitionIdentity(native.observation),
      nativeEpoch: native.epoch, serviceID: native.service_id,
      track: PlaybackTrackID(native.track), mediaRevision: native.media_revision,
      generation: generation)
    revision = native.revision
    if native.available && native.byte_delta > 0 && native.interval_us > 0 {
      let time = native.anchor_pts
      let anchor: Anchor? =
        time.valid && time.timescale > 0 && native.anchor_offset >= 0
        ? Anchor(
          pts: PlaybackTime(
            value: time.value, timescale: time.timescale,
            epoch: time.epoch, valid: true), offset: native.anchor_offset) : nil
      value = Value(
        byteDelta: native.byte_delta, intervalMicroseconds: native.interval_us, anchor: anchor)
    } else {
      value = nil
    }
  }
}
