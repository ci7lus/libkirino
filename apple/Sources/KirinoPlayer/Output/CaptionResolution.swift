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
  var normalizedAperture = CGRect(x: 0, y: 0, width: 1, height: 1)
  var fit = CaptionFit.fit
  var viewportCanvas = false
  var viewportClip: CGRect?
  func clip(in viewport: CGSize, raster: CGSize) -> CGRect {
    if let c = viewportClip {
      return CGRect(
        x: c.minX * viewport.width, y: c.minY * viewport.height,
        width: c.width * viewport.width,
        height: c.height * viewport.height)
    }
    let f = frame(in: viewport, raster: raster)
    return CGRect(
      x: f.minX + normalizedAperture.minX * f.width, y: f.minY + normalizedAperture.minY * f.height,
      width: normalizedAperture.width * f.width, height: normalizedAperture.height * f.height
    ).intersection(CGRect(origin: .zero, size: viewport))
  }
  func frame(in viewport: CGSize, raster: CGSize) -> CGRect {
    guard viewport.width > 0, viewport.height > 0, raster.width > 0, raster.height > 0 else {
      return .zero
    }
    if viewportCanvas { return CGRect(origin: .zero, size: viewport) }
    let crop = CGRect(
      x: normalizedAperture.minX * raster.width, y: normalizedAperture.minY * raster.height,
      width: normalizedAperture.width * raster.width,
      height: normalizedAperture.height * raster.height)
    let scale =
      fit == .fit
      ? min(viewport.width / crop.width, viewport.height / crop.height)
      : max(viewport.width / crop.width, viewport.height / crop.height)
    return CGRect(
      x: (viewport.width - crop.width * scale) / 2 - crop.minX * scale,
      y: (viewport.height - crop.height * scale) / 2 - crop.minY * scale,
      width: raster.width * scale, height: raster.height * scale)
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
  static func resolve(
    resolution: CaptionResolution, fit: CaptionFit, video: CaptionVideoGeometry?,
    display: CaptionDisplayGeometry?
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
    let layout: ImageOutputLayout
    do {
      layout = try ImageOutputLayout.make(
        width: video.width, height: video.height, sarNumerator: video.sarNumerator,
        sarDenominator: video.sarDenominator)
    } catch { return .failed(.limit) }
    let normalized = CGRect(
      x: aperture.minX / bounds.width, y: aperture.minY / bounds.height,
      width: aperture.width / bounds.width, height: aperture.height / bounds.height)
    let presentation = CaptionPresentationGeometry(normalizedAperture: normalized, fit: fit)
    if resolution == .video {
      guard layout.width <= 4096, layout.height <= 4096,
        layout.width * layout.height <= 4096 * 2160
      else { return .failed(.limit) }
      return .ready(
        .init(
          target: CaptionTarget(
            pixelWidth: Int32(layout.width), pixelHeight: Int32(layout.height)),
          presentation: presentation))
    }
    guard let display else { return .pending }
    let size = display.pointSize
    guard [size.width, size.height, display.backingScale].allSatisfy({ $0.isFinite }),
      display.backingScale > 0
    else { return .failed(.unsupported) }
    guard size.width > 0, size.height > 0 else { return .pending }
    let width = (size.width * display.backingScale).rounded()
    let height = (size.height * display.backingScale).rounded()
    guard width >= 1, height >= 1, width <= 4096, height <= 4096, width * height <= 4096 * 2160
    else { return .failed(.limit) }
    let frame = presentation.frame(
      in: CGSize(width: width, height: height),
      raster: CGSize(width: layout.width, height: layout.height))
    let rect = CGRect(
      x: frame.minX.rounded(), y: frame.minY.rounded(), width: frame.width.rounded(),
      height: frame.height.rounded())
    let target = CaptionTarget(
      pixelWidth: Int32(width), pixelHeight: Int32(height), videoRect: rect)
    guard target.isValid else { return .failed(.limit) }
    let crop = presentation.clip(
      in: CGSize(width: width, height: height),
      raster: CGSize(width: layout.width, height: layout.height))
    let clip = CGRect(
      x: crop.minX / width, y: crop.minY / height, width: crop.width / width,
      height: crop.height / height)
    return .ready(
      .init(
        target: target,
        presentation: .init(fit: fit, viewportCanvas: true, viewportClip: clip))
    )
  }
}
