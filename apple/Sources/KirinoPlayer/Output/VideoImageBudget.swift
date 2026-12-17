// SPDX-License-Identifier: MPL-2.0
import CoreMedia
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

/// Upper estimate for a copy or a composition destination.
/// The bridge measures an IOSurface-backed buffer by its
/// allocation, which exceeds `CVPixelBufferGetDataSize`; callers pass this as
/// both the reservation and `max_bytes`, then adjust to the reported bytes.
/// Plane padding grows with size: an 8K P010 surface allocates 17,344 bytes
/// beyond its plane rows.
func videoSampleCopyEstimate(_ source: CVPixelBuffer, destination: CMVideoDimensions? = nil) -> Int
{
  let height = destination.map { Int($0.height) } ?? CVPixelBufferGetHeight(source)
  let width = destination.map { Int($0.width) } ?? CVPixelBufferGetWidth(source)
  let resized = height != CVPixelBufferGetHeight(source) || width != CVPixelBufferGetWidth(source)
  let bytesPerRow: Int
  if resized {
    let format = CVPixelBufferGetPixelFormatType(source)
    let ten =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    bytesPerRow = width * (ten ? 2 : 1)
  } else {
    bytesPerRow = CVPixelBufferGetBytesPerRowOfPlane(source, 0)
  }
  let row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, bytesPerRow)
  let estimate =
    IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * (height + (height + 1) / 2)) + 65_536
  if resized { return estimate }
  return max(
    CVPixelBufferGetDataSize(source),
    CVPixelBufferGetIOSurface(source).map { IOSurfaceGetAllocSize($0.takeUnretainedValue()) }
      ?? 0, estimate)
}
