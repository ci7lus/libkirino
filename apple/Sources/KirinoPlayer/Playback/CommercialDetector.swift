// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

/// Silences heard in decoded audio. A worker feeds it while the session reads.
/// Times are media microseconds.
final class CommercialDetector: @unchecked Sendable {
  let native: OpaquePointer
  init?() {
    var pointer: OpaquePointer?
    guard kirino_commercial_detector_create(&pointer) == KIRINO_OK, let pointer else { return nil }
    native = pointer
  }
  deinit { kirino_commercial_detector_release(native) }
  /// A change of source, service, audio track, or timeline.
  func reset() { kirino_commercial_detector_reset(native) }
  /// A seek. Entries stay, and later ones are not linked to them.
  func beginRange() { kirino_commercial_detector_begin_range(native) }
  func configureNotifications(enabled: Bool, generation: UInt64) {
    kirino_commercial_detector_configure_notifications(native, enabled, generation)
  }
  func requireScope(generation: UInt64, nativeEpoch: UInt64, audioRevision: UInt64) {
    kirino_commercial_detector_require_scope(
      native,
      .init(
        generation: generation, native_epoch: nativeEpoch, audio_revision: audioRevision))
  }
  func takeBreaks(
    at position: Int64, generation: UInt64, nativeEpoch: UInt64,
    audioRevision: UInt64
  ) -> [CommercialBreakSuspected] {
    var out = [KirinoCommercialBreak](repeating: .init(), count: 64)
    let count = kirino_commercial_detector_take_breaks(
      native, position,
      .init(
        generation: generation, native_epoch: nativeEpoch, audio_revision: audioRevision), &out,
      out.count)
    return out.prefix(count).map {
      CommercialBreakSuspected(
        start: .init(value: $0.start_us, timescale: 1_000_000, epoch: 0),
        decision: .init(value: $0.decision_us, timescale: 1_000_000, epoch: 0))
    }
  }
  /// Newest first, at most 45 s before the position.
  func anchors(before position: Int64) -> [Int64] {
    var out = [Int64](repeating: 0, count: 64)
    let count = kirino_commercial_detector_anchors(native, position, &out, out.count)
    return Array(out.prefix(count))
  }
}
