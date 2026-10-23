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
enum RecordingSeekTarget: Sendable, Equatable {
  case mediaTime(PlaybackTime)
  case byteOffset(UInt64)
}
