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
  /// Newest first, at most 45 s before the position.
  func anchors(before position: Int64) -> [Int64] {
    var out = [Int64](repeating: 0, count: 64)
    let count = kirino_commercial_detector_anchors(native, position, &out, out.count)
    return Array(out.prefix(count))
  }
}
