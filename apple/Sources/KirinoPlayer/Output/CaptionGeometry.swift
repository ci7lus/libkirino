// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import Foundation
import KirinoAppleBridge

public enum CaptionFit: Sendable, Equatable { case fit, fill }
public struct CaptionTarget: Sendable, Equatable {
  public let pixelWidth: Int32
  public let pixelHeight: Int32
  public let videoRect: CGRect
  public let sarNumerator: Int32
  public let sarDenominator: Int32
  public let mode: CaptionFit
  public init(
    pixelWidth: Int32, pixelHeight: Int32, videoRect: CGRect? = nil,
    sarNumerator: Int32 = 1, sarDenominator: Int32 = 1, mode: CaptionFit = .fit
  ) {
    self.pixelWidth = pixelWidth
    self.pixelHeight = pixelHeight
    self.videoRect =
      videoRect ?? CGRect(x: 0, y: 0, width: Int(pixelWidth), height: Int(pixelHeight))
    self.sarNumerator = sarNumerator
    self.sarDenominator = sarDenominator
    self.mode = mode
  }
  var isValid: Bool {
    let r = videoRect
    return pixelWidth > 0 && pixelHeight > 0 && pixelWidth <= 4096 && pixelHeight <= 4096
      && Int64(pixelWidth) * Int64(pixelHeight) <= 4096 * 2160
      && sarNumerator > 0 && sarDenominator > 0
      && [r.origin.x, r.origin.y, r.width, r.height].allSatisfy {
        $0.isFinite && $0 == $0.rounded()
      }
      && r.width > 0 && r.height > 0 && r.width <= 4096 && r.height <= 4096
      && r.width * r.height <= 4096 * 2160 && abs(r.origin.x) <= 4096
      && abs(r.origin.y) <= 4096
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
    guard width >= 1, height >= 1, width <= 4096, height <= 4096, width * height <= 4096 * 2160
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
      pixelWidth: Int32(width), pixelHeight: Int32(height), videoRect: rect,
      sarNumerator: sarNumerator, sarDenominator: sarDenominator, mode: mode)
    guard target.isValid else { throw PlaybackFailure.limit }
    return target
  }
}
