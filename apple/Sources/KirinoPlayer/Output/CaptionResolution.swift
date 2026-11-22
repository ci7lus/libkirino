// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation

public enum CaptionResolution: Sendable, Equatable {
  case video
  case display
  case fixed(CaptionTarget)
}

struct CaptionDisplayGeometry: Sendable, Equatable {
  let pointSize: CGSize
  let backingScale: CGFloat
}

struct CaptionVideoGeometry: Sendable, Equatable {
  let width: Int
  let height: Int
  let aperture: CGRect
  let sarNumerator: UInt64
  let sarDenominator: UInt64
  init(
    width: Int, height: Int, aperture: CGRect? = nil, sarNumerator: UInt64 = 1,
    sarDenominator: UInt64 = 1
  ) {
    self.width = width
    self.height = height
    self.aperture = aperture ?? CGRect(x: 0, y: 0, width: width, height: height)
    self.sarNumerator = sarNumerator
    self.sarDenominator = sarDenominator
  }
  static func read(_ sample: CMSampleBuffer) -> Self? {
    guard let pixel = CMSampleBufferGetImageBuffer(sample) else { return nil }
    let sar = try? ImageVideoMetadata.pixelAspectRatio(pixel)
    let aperture = CMSampleBufferGetFormatDescription(sample).map {
      CMVideoFormatDescriptionGetCleanAperture($0, originIsAtTopLeft: true)
    }
    return Self(
      width: CVPixelBufferGetWidth(pixel), height: CVPixelBufferGetHeight(pixel),
      aperture: aperture, sarNumerator: sar?.0 ?? 0, sarDenominator: sar?.1 ?? 0)
  }
}

struct CaptionPresentationGeometry: Sendable, Equatable {
  struct DisplayRaster: Sendable, Equatable {
    let videoSize: CGSize
    let videoFrame: CGRect
  }

  var normalizedAperture = CGRect(x: 0, y: 0, width: 1, height: 1)
  var fit = CaptionFit.fit
  var displayRaster: DisplayRaster?
  func clip(in viewport: CGSize, raster: CGSize) -> CGRect {
    let f = videoFrame(in: viewport, videoSize: displayRaster?.videoSize ?? raster)
    return CGRect(
      x: f.minX + normalizedAperture.minX * f.width, y: f.minY + normalizedAperture.minY * f.height,
      width: normalizedAperture.width * f.width, height: normalizedAperture.height * f.height
    ).intersection(CGRect(origin: .zero, size: viewport))
  }
  func frame(in viewport: CGSize, raster: CGSize) -> CGRect {
    let video = videoFrame(in: viewport, videoSize: displayRaster?.videoSize ?? raster)
    guard let displayRaster else { return video }
    // Map the raster canvas through the video frame so the old raster follows a
    // differently shaped viewport while the next raster size is deferred.
    let source = displayRaster.videoFrame
    let scaleX = video.width / source.width
    let scaleY = video.height / source.height
    return CGRect(
      x: video.minX - source.minX * scaleX, y: video.minY - source.minY * scaleY,
      width: raster.width * scaleX, height: raster.height * scaleY)
  }
  private func videoFrame(in viewport: CGSize, videoSize: CGSize) -> CGRect {
    guard viewport.width > 0, viewport.height > 0, videoSize.width > 0, videoSize.height > 0 else {
      return .zero
    }
    let crop = CGRect(
      x: normalizedAperture.minX * videoSize.width, y: normalizedAperture.minY * videoSize.height,
      width: normalizedAperture.width * videoSize.width,
      height: normalizedAperture.height * videoSize.height)
    let scale =
      fit == .fit
      ? min(viewport.width / crop.width, viewport.height / crop.height)
      : max(viewport.width / crop.width, viewport.height / crop.height)
    return CGRect(
      x: (viewport.width - crop.width * scale) / 2 - crop.minX * scale,
      y: (viewport.height - crop.height * scale) / 2 - crop.minY * scale,
      width: videoSize.width * scale, height: videoSize.height * scale)
  }
}
struct ResolvedCaptionGeometry: Sendable, Equatable {
  let target: CaptionTarget
  let presentation: CaptionPresentationGeometry
}
enum CaptionRasterGeometry: Sendable, Equatable {
  case pending
  case failed(CaptionFailure)
  case ready(CaptionTarget)
}
enum CaptionResolutionAvailability: Sendable, Equatable {
  case pending
  case failed(CaptionFailure)
  case ready(ResolvedCaptionGeometry)
  var raster: CaptionRasterGeometry {
    switch self {
    case .pending: return .pending
    case .failed(let failure): return .failed(failure)
    case .ready(let value): return .ready(value.target)
    }
  }
  var presentation: CaptionPresentationGeometry? {
    if case .ready(let value) = self { return value.presentation }
    return nil
  }
}
enum CaptionResolutionResolver {
  /// The size within the raster limit, or nil when it is over and `oversize` is `.fail`.
  /// A reduced size keeps the aspect ratio and rounds down.
  static func fitted(width: CGFloat, height: CGFloat, oversize: CaptionOversize) -> CGSize? {
    let side = CGFloat(CaptionTarget.maxSide)
    let pixels = CGFloat(CaptionTarget.maxPixels)
    if width <= side, height <= side, width * height <= pixels {
      return CGSize(width: width, height: height)
    }
    guard oversize == .reduce else { return nil }
    let scale = min(side / width, side / height, (pixels / (width * height)).squareRoot())
    let reduced = CGSize(
      width: (width * scale).rounded(.down), height: (height * scale).rounded(.down))
    return reduced.width >= 1 && reduced.height >= 1 ? reduced : nil
  }
  static func resolve(
    resolution: CaptionResolution, fit: CaptionFit, video: CaptionVideoGeometry?,
    display: CaptionDisplayGeometry?, oversize: CaptionOversize = .reduce
  ) -> CaptionResolutionAvailability {
    if case .fixed(let target) = resolution {
      return target.isValid
        ? .ready(.init(target: target, presentation: .init(fit: fit))) : .failed(.limit)
    }
    guard let video else { return .pending }
    let bounds = CGRect(x: 0, y: 0, width: video.width, height: video.height)
    let aperture = video.aperture
    guard video.width > 0, video.height > 0, video.sarNumerator > 0, video.sarDenominator > 0,
      [aperture.minX, aperture.minY, aperture.width, aperture.height].allSatisfy({
        $0.isFinite
      }),
      aperture.width > 0, aperture.height > 0, bounds.contains(aperture)
    else { return .failed(.unsupported) }
    // Square pixels, rounded as image capture rounds them, before any reduction.
    let squareWidth =
      (Double(video.width) * Double(video.sarNumerator) / Double(video.sarDenominator))
      .rounded()
    guard squareWidth.isFinite, squareWidth >= 1, squareWidth <= Double(Int32.max) else {
      return .failed(.limit)
    }
    let layout = (width: Int(squareWidth), height: video.height)
    let normalized = CGRect(
      x: aperture.minX / bounds.width, y: aperture.minY / bounds.height,
      width: aperture.width / bounds.width, height: aperture.height / bounds.height)
    let presentation = CaptionPresentationGeometry(normalizedAperture: normalized, fit: fit)
    if resolution == .video {
      guard
        let size = fitted(
          width: CGFloat(layout.width), height: CGFloat(layout.height),
          oversize: oversize)
      else { return .failed(.limit) }
      return .ready(
        .init(
          target: CaptionTarget(
            pixelWidth: Int32(size.width), pixelHeight: Int32(size.height)),
          presentation: presentation))
    }
    guard let display else { return .pending }
    let size = display.pointSize
    guard [size.width, size.height, display.backingScale].allSatisfy({ $0.isFinite }),
      display.backingScale > 0
    else { return .failed(.unsupported) }
    guard size.width > 0, size.height > 0 else { return .pending }
    let pixels = CGSize(
      width: (size.width * display.backingScale).rounded(),
      height: (size.height * display.backingScale).rounded())
    guard pixels.width >= 1, pixels.height >= 1,
      let canvas = fitted(width: pixels.width, height: pixels.height, oversize: oversize)
    else { return .failed(.limit) }
    let videoSize = CGSize(width: layout.width, height: layout.height)
    let frame = presentation.frame(in: canvas, raster: videoSize)
    let rect = CGRect(
      x: frame.minX.rounded(), y: frame.minY.rounded(), width: frame.width.rounded(),
      height: frame.height.rounded())
    let target = CaptionTarget(
      pixelWidth: Int32(canvas.width), pixelHeight: Int32(canvas.height), videoRect: rect)
    guard target.isValid else { return .failed(.limit) }
    return .ready(
      .init(
        target: target,
        presentation: .init(
          normalizedAperture: normalized, fit: fit,
          displayRaster: .init(videoSize: videoSize, videoFrame: frame)))
    )
  }
}
