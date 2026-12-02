// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

final class NativeRecordingOrigin: @unchecked Sendable {
  let handle: OpaquePointer
  let information: RecordingStartInformation
  init?(analysis: OpaquePointer) {
    var p: OpaquePointer?
    guard kirino_analysis_recording_origin(analysis, &p) == KIRINO_OK, let p else { return nil }
    handle = p
    information = RecordingStartInformation(kirino_recording_origin_view(p)!.pointee)
  }
  deinit { kirino_recording_origin_release(handle) }
}
/// A live publication keeps its original reception stamp until native code
/// validates it against an actual DVR reader. It is never presentation metadata.
struct PendingRawDVRSeed: Sendable {
  let origin: NativeRecordingOrigin
  let input: LiveInputSession
  let reception: DVRReceptionScope
  func matches(_ next: DVRPlaybackSource) -> Bool {
    input === next.input && next.clock.isTLV
      && reception.receptionID == next.reception.receptionID
      && reception.connectionRevision == next.reception.connectionRevision
  }
}
struct RecordingCacheTarget: Sendable, Equatable {
  let mediaTime: PlaybackTime
  let serviceID: UInt16
}
enum RecordingSeekTarget: Sendable, Equatable {
  case mediaTime(PlaybackTime)
  case byteOffset(UInt64, cache: RecordingCacheTarget? = nil)
  /// A media-time seek without a lookup: MMT has none, and a commercial skip
  /// already knows the byte. The seek starts at a byte position before the
  /// time and drops output before it; `readAllowance` widens the pre-roll
  /// read bound by the bytes estimated between the two.
  case estimatedMediaTime(PlaybackTime, byteOffset: UInt64, readAllowance: UInt64)
  var startsAtByte: Bool {
    if case .mediaTime = self { return false }
    return true
  }
}
