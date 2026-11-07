// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge

public enum CaptionFit: Sendable, Equatable { case fit, fill }
/// What a `.video` or `.display` caption raster does when it would exceed the raster
/// limit of 8192 pixels per side and 8192 × 4320 pixels in all.
public enum CaptionOversize: Sendable, Equatable {
  /// Render at the largest size within the limit with the same aspect ratio.
  case reduce
  /// Report `limit` and show no captions.
  case fail
}
public struct CaptionTarget: Sendable, Equatable {
  /// BS8K video, 7680 × 4320, fits; so do 8K and scaled 5K displays.
  static let maxSide = 8192
  static let maxPixels = 8192 * 4320
  public let pixelWidth: Int32
  public let pixelHeight: Int32
  public let videoRect: CGRect
  public init(
    pixelWidth: Int32, pixelHeight: Int32, videoRect: CGRect? = nil
  ) {
    self.pixelWidth = pixelWidth
    self.pixelHeight = pixelHeight
    self.videoRect =
      videoRect ?? CGRect(x: 0, y: 0, width: Int(pixelWidth), height: Int(pixelHeight))
  }
  var isValid: Bool {
    let r = videoRect
    let side = CGFloat(Self.maxSide)
    return pixelWidth > 0 && pixelHeight > 0 && Int(pixelWidth) <= Self.maxSide
      && Int(pixelHeight) <= Self.maxSide
      && Int(pixelWidth) * Int(pixelHeight) <= Self.maxPixels
      && [r.origin.x, r.origin.y, r.width, r.height].allSatisfy {
        $0.isFinite && $0 == $0.rounded()
      }
      && r.width > 0 && r.height > 0 && r.width <= side && r.height <= side
      && r.width * r.height <= CGFloat(Self.maxPixels) && abs(r.origin.x) <= side
      && abs(r.origin.y) <= side
  }
  var request: KirinoCaptionRenderRequest {
    var result = KirinoCaptionRenderRequest()
    result.width = pixelWidth
    result.height = pixelHeight
    result.video_x = Int32(videoRect.origin.x)
    result.video_y = Int32(videoRect.origin.y)
    result.video_width = Int32(videoRect.width)
    result.video_height = Int32(videoRect.height)
    return result
  }
}
public enum CaptionGeometry {
  public static func forDisplay(
    pointSize: CGSize, backingScale: CGFloat, videoSize: CGSize,
    sarNumerator: Int32 = 1, sarDenominator: Int32 = 1, mode: CaptionFit = .fit
  ) throws -> CaptionTarget {
    guard
      [pointSize.width, pointSize.height, videoSize.width, videoSize.height, backingScale]
        .allSatisfy({ $0.isFinite && $0 > 0 }), sarNumerator > 0, sarDenominator > 0
    else { throw PlaybackFailure.invalidValue }
    let width = (pointSize.width * backingScale).rounded()
    let height = (pointSize.height * backingScale).rounded()
    guard width >= 1, height >= 1, width <= CGFloat(CaptionTarget.maxSide),
      height <= CGFloat(CaptionTarget.maxSide), width * height <= CGFloat(CaptionTarget.maxPixels)
    else { throw PlaybackFailure.limit }
    let videoWidth = videoSize.width * CGFloat(sarNumerator) / CGFloat(sarDenominator)
    guard videoWidth.isFinite else { throw PlaybackFailure.invalidValue }
    let scale =
      mode == .fit
      ? min(width / videoWidth, height / videoSize.height)
      : max(width / videoWidth, height / videoSize.height)
    let rw = (videoWidth * scale).rounded()
    let rh = (videoSize.height * scale).rounded()
    let rect = CGRect(
      x: ((width - rw) / 2).rounded(), y: ((height - rh) / 2).rounded(), width: rw, height: rh
    )
    let target = CaptionTarget(
      pixelWidth: Int32(width), pixelHeight: Int32(height), videoRect: rect)
    guard target.isValid else { throw PlaybackFailure.limit }
    return target
  }
}
