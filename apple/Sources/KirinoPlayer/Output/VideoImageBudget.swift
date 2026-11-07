// SPDX-License-Identifier: MPL-2.0
import CoreVideo
import IOSurface
import KirinoAppleBridge

final class VideoImageBudget: @unchecked Sendable {
  let native: OpaquePointer
  let policy: KirinoVideoLimits
  init(limits: PlaybackLimits) throws {
    var pointer: OpaquePointer?
    var policy = kirino_video_default_limits()
    policy.max_image_bytes = limits.maxMediaBytes
    policy.max_bytes = limits.maxVideoBytes
    let status = kirino_video_budget_create(&policy, &pointer)
    guard status == KIRINO_OK, let pointer else {
      throw status == KIRINO_LIMIT ? PlaybackFailure.limit : .failed(code: Int32(status.rawValue))
    }
    native = pointer
    self.policy = policy
  }
  var usage: KirinoVideoUsage {
    var value = KirinoVideoUsage()
    kirino_video_budget_usage(native, &value)
    return value
  }
  deinit { kirino_video_budget_release(native) }
}

/// Upper estimate of the bytes `kirino_apple_copy_video_sample` accounts for a
/// copy of `source`. The bridge measures an IOSurface-backed copy by its
/// allocation, which exceeds `CVPixelBufferGetDataSize`; callers pass this as
/// both the reservation and `max_bytes`, then adjust to the reported bytes.
/// Plane padding grows with size: an 8K P010 surface allocates 17,344 bytes
/// beyond its plane rows.
func videoSampleCopyEstimate(_ source: CVPixelBuffer) -> Int {
  let height = CVPixelBufferGetHeight(source)
  let row = IOSurfaceAlignProperty(
    kIOSurfaceBytesPerRow, CVPixelBufferGetBytesPerRowOfPlane(source, 0))
  return max(
    CVPixelBufferGetDataSize(source),
    CVPixelBufferGetIOSurface(source).map { IOSurfaceGetAllocSize($0.takeUnretainedValue()) }
      ?? 0,
    IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * (height + (height + 1) / 2)) + 65_536)
}
