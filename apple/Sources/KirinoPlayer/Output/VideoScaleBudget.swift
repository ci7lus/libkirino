// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge

final class VideoScaleBudget: @unchecked Sendable {
  let native: OpaquePointer
  init(limits: PlaybackLimits) throws {
    var pointer: OpaquePointer?
    let status = kirino_apple_video_scale_budget_create(
      limits.maxScaledVideoFrames,
      limits.maxScaledVideoLiveBytes, limits.maxScaledVideoCacheBytes, &pointer)
    guard status == KIRINO_OK, let pointer else {
      throw status == KIRINO_LIMIT ? PlaybackFailure.limit : .failed(code: Int32(status.rawValue))
    }
    native = pointer
  }
  deinit { kirino_apple_video_scale_budget_release(native) }
}
