// SPDX-License-Identifier: MPL-2.0
import CoreImage
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

struct ImageCaptureCandidate: Sendable {
  let video: ObservedVideo
  var captions: AppliedCaptionSnapshot?
  var captionStamp: VideoObservationStamp?
  var captionStatus: ImageCaptureCaptionStatus = .notRequested

  func canUseInlineCaption(
    _ receipt: AppliedCaptionSnapshot, at clock: CMTime,
    withoutComponents: Set<CaptionPlane>
  ) -> Bool {
    let identity = video.identity
    guard receipt.output == .normal, receipt.activity == .active,
      receipt.scope.generation == identity.scope.generation
    else { return false }
    if let captionIdentity = receipt.identity {
      guard captionIdentity.scope == identity.scope,
        captionIdentity.nativeEpoch == identity.nativeEpoch,
        captionIdentity.trackID == identity.trackID
      else { return false }
      if captionIdentity == identity { return true }
    }
    let pts = identity.pts.cmTime
    let duration = identity.duration.cmTime
    let position = DisplayObservation.covers(clock, pts: pts, duration: duration) ? clock : pts
    if receipt.image == nil && withoutComponents.count == 2 { return true }
    guard let observedAt = receipt.position, observedAt.epoch == identity.scope.epoch,
      observedAt.valid
    else { return false }
    if DisplayObservation.covers(observedAt.cmTime, pts: pts, duration: duration) { return true }
    guard CMTimeCompare(observedAt.cmTime, position) <= 0 else { return false }
    let hasRenderedPlane = receipt.caption.image != nil || receipt.superimpose.image != nil
    return receipt.planesForCapture.allSatisfy { (kind, plane) in
      // A plane without a raster contributes no pixels to the applied overlay.
      if hasRenderedPlane && plane.image == nil { return true }
      switch plane.state {
      case .hidden, .absent: return true
      case .unobserved: return withoutComponents.contains(kind)
      case .available:
        // The subtitle store stamps cue times with the decoder epoch.
        guard plane.start.epoch == identity.nativeEpoch,
          plane.start.valid, CMTimeCompare(plane.start.cmTime, position) <= 0
        else { return false }
        return !plane.end.valid
          || (plane.end.epoch == identity.nativeEpoch
            && CMTimeCompare(position, plane.end.cmTime) < 0)
      default: return false
      }
    }
  }

  mutating func useCaption(
    _ receipt: AppliedCaptionSnapshot, stamp: VideoObservationStamp,
    withoutComponents: Set<CaptionPlane> = []
  ) {
    if receipt.image == nil
      && !receipt.planesForCapture.allSatisfy({ (kind, plane) in
        plane.state == .absent || plane.state == .hidden || withoutComponents.contains(kind)
      })
    {
      captionStatus = .unavailable(.captionUnobserved)
      return
    }
    captions = receipt.identifying(video.identity)
    captionStamp = stamp
    captionStatus = receipt.image == nil ? .absent : .applied
  }

  func copy(budget: PresentationBudget) async throws -> DisplayImageSource {
    let task = Task.detached {
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      return try ImageCapture.copy(
        video, captions: captions, captionObservation: captionStamp,
        budget: budget, captionStatus: captionStatus)
    }
    return try await withTaskCancellationHandler {
      try await task.value
    } onCancel: {
      task.cancel()
    }
  }
}

extension AppliedCaptionSnapshot {
  fileprivate var planesForCapture: [(CaptionPlane, AppliedCaptionPlane)] {
    [(.caption, caption), (.superimpose, superimpose)]
  }
}

enum ImageCapture {
  typealias CaptionRaster = (image: CaptionImage, target: CaptionTarget)

  static func redrawCaptions(
    for source: DisplayImageSource, request: ImageCaptureRequest, coordinator: CaptionCoordinator
  ) async throws -> CaptionRaster? {
    guard request.includeCaptions, let receipt = source.captions, receipt.image != nil
    else { return nil }
    guard let video = CaptionVideoGeometry.read(source.sample) else {
      throw ImageCaptureFailure.invalidRequest
    }
    let layout = try ImageOutputLayout.make(
      aperture: video.aperture, sarNumerator: video.sarNumerator,
      sarDenominator: video.sarDenominator, minimumOutputHeight: request.minimumOutputHeight)
    // Captions are positioned relative to the entire coded picture. Apply the same
    // magnification as the visible aperture without moving the origin of the caption plane.
    let target: CaptionTarget
    if CGFloat(layout.height) > video.aperture.height.rounded() {
      let width = (Double(video.width) * Double(layout.width) / video.aperture.width).rounded()
      let height = (Double(video.height) * Double(layout.height) / video.aperture.height).rounded()
      guard width <= CGFloat(CaptionTarget.maxSide), height <= CGFloat(CaptionTarget.maxSide)
      else { throw ImageCaptureFailure.limit }
      target = CaptionTarget(pixelWidth: Int32(width), pixelHeight: Int32(height))
      guard target.isValid else { throw ImageCaptureFailure.limit }
    } else {
      let geometry = CaptionResolutionResolver.resolve(
        resolution: .video, fit: .fit, video: video, display: nil)
      guard case .ready(let resolved) = geometry else {
        throw geometry == .failed(.limit) ? ImageCaptureFailure.limit : .invalidRequest
      }
      target = resolved.target
    }
    guard receipt.geometry?.target != target else { return nil }

    do {
      var images: [CaptionImage] = []
      for (_, plane) in receipt.planesForCapture where plane.image != nil {
        guard let document = plane.document else { throw ImageCaptureFailure.encodingFailed }
        images.append(
          try await coordinator.renderImage(
            document: document, target: target, fonts: plane.fonts))
      }
      guard let image = CaptionImage(combining: images) else {
        throw ImageCaptureFailure.encodingFailed
      }
      return (image, target)
    } catch PlaybackFailure.limit {
      throw ImageCaptureFailure.limit
    } catch is CancellationError {
      throw ImageCaptureFailure.cancelled
    } catch {
      throw ImageCaptureFailure.encodingFailed
    }
  }

  static let bandRows = 256
  /// Peak footprint beyond the raster, measured per capture in a fresh process on
  /// Apple M1 Pro (ImageCaptureFootprintTests): PNG/JPEG about 16 MiB at 8K;
  /// CoreImage HEIF 7.1 (4K) and 5.7 (8K) bytes per pixel for HLG, 4.1 and 3.1
  /// for sRGB. ImageIO HEIF from the converted SDR raster needs more workspace
  /// (109 MiB including the raster at 4K and 379 MiB at 8K for PQ-to-SDR).
  static func workBytes(
    layout: ImageOutputLayout, color: ImageOutputColor, bandRows: Int,
    encoding: ImageEncoding?, customConversion: Bool = false
  ) -> Int {
    let pixels = layout.width * layout.height
    let band = layout.width * min(bandRows, layout.height) * 24
    switch encoding {
    case nil: return band
    case .png, .jpeg: return band + pixels / 4
    case .heif:
      let overhead = (customConversion ? 48 : 16) * 1024 * 1024
      return max(band, pixels * (color.isHDR || customConversion ? 7 : 4) + overhead)
    }
  }
  static func render(
    _ source: DisplayImageSource, request: ImageCaptureRequest, captionRaster: CaptionRaster? = nil,
    bandRows: Int = ImageCapture.bandRows
  ) throws -> CapturedImage {
    return try autoreleasepool {
      try request.validate()
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      let pixel = source.pixelBuffer
      let interpretation = try ImageVideoMetadata.resolveColor(source.sample)
      let (numerator, denominator) = try ImageVideoMetadata.pixelAspectRatio(pixel)
      let (color, encoding) = request.plan(transfer: interpretation.transfer)
      let customConversion = interpretation.transfer == 11 || color == .sRGBMappedFromPQ
      guard let description = CMSampleBufferGetFormatDescription(source.sample) else {
        throw ImageCaptureFailure.unsupportedPixelFormat
      }
      let aperture = CMVideoFormatDescriptionGetCleanAperture(
        description, originIsAtTopLeft: true)
      let bounds = CGRect(
        x: 0, y: 0, width: CVPixelBufferGetWidth(pixel),
        height: CVPixelBufferGetHeight(pixel))
      guard aperture.minX.isFinite, aperture.minY.isFinite, bounds.contains(aperture) else {
        throw ImageCaptureFailure.invalidRequest
      }
      let (sourceMetadata, sourceAperture) = try ImageVideoMetadata.sourceMetadata(source.sample)
      ImageVideoMetadata.apply(interpretation, to: pixel)
      let layout = try ImageOutputLayout.make(
        aperture: aperture,
        sarNumerator: numerator, sarDenominator: denominator,
        minimumOutputHeight: request.minimumOutputHeight)
      let capacity = encoding == nil ? 0 : ImageEncoder.capacity(for: layout)
      try source.lease.adjust(
        to: CVPixelBufferGetDataSize(pixel) + layout.byteCount
          + workBytes(
            layout: layout, color: color, bandRows: bandRows, encoding: encoding,
            customConversion: customConversion))
      let outputSpace =
        switch color {
        case .hlg: CGColorSpace.itur_2100_HLG
        case .pq: CGColorSpace.itur_2100_PQ
        default: CGColorSpace.sRGB
        }
      guard let sRGB = CGColorSpace(name: CGColorSpace.sRGB),
        let colorSpace = CGColorSpace(name: outputSpace),
        let working =
          color.isHDR || customConversion
          ? CGColorSpace(name: CGColorSpace.extendedLinearSRGB) : sRGB
      else {
        throw ImageCaptureFailure.unsupportedColorMetadata
      }
      let raster = try ImageRasterOwner(count: layout.byteCount, lease: source.lease)
      if color == .sRGBMappedFromHLG {
        do { try HLGToSDRMapper.shared().map(pixel, into: pixel) } catch {
          throw error as? HLGMappingFailure == .unsupportedPixelFormat
            ? ImageCaptureFailure.unsupportedPixelFormat : .encodingFailed
        }
      }
      var image =
        customConversion
        ? try CaptureSDRColorConverter.image(for: pixel, color: interpretation)
        : CIImage(cvPixelBuffer: pixel)
      let crop = CGRect(
        x: aperture.minX, y: bounds.height - aperture.maxY,
        width: aperture.width, height: aperture.height)
      let outputBounds = CGRect(x: 0, y: 0, width: layout.width, height: layout.height)
      let zoomX = Double(layout.width) / crop.width
      let zoomY = Double(layout.height) / crop.height
      image = image.cropped(to: crop).clampedToExtent()
        .transformed(by: CGAffineTransform(translationX: -crop.minX, y: -crop.minY))
        .transformed(by: CGAffineTransform(scaleX: zoomX, y: zoomY))
        .cropped(to: outputBounds)
      // Composite in final pixels so the caption raster never passes through the
      // lower resolution of the decoded frame.
      if request.includeCaptions, let captions = captionRaster?.image ?? source.captions?.image,
        captions.size.width > 0,
        captions.size.height > 0
      {
        let videoRect: CGRect
        if let target = captionRaster?.target ?? source.captions?.geometry?.target {
          videoRect = target.videoRect
        } else {
          let squareWidth = bounds.width * Double(numerator) / Double(denominator)
          let scale = min(
            squareWidth / captions.size.width, bounds.height / captions.size.height)
          videoRect = CGRect(
            x: -(squareWidth - captions.size.width * scale) / (2 * scale),
            y: -(bounds.height - captions.size.height * scale) / (2 * scale),
            width: squareWidth / scale, height: bounds.height / scale)
        }
        let scaleX = bounds.width * zoomX / videoRect.width
        let scaleY = bounds.height * zoomY / videoRect.height
        for region in captions.regions {
          let overlay = CIImage(cgImage: region.image, options: [.colorSpace: sRGB])
            .transformed(
              by: CGAffineTransform(
                scaleX: region.rect.width * scaleX / Double(region.image.width),
                y: region.rect.height * scaleY / Double(region.image.height))
            )
            .transformed(
              by: CGAffineTransform(
                translationX: (region.rect.minX - videoRect.minX) * scaleX - crop.minX * zoomX,
                y: (bounds.height - crop.minY) * zoomY - (region.rect.maxY - videoRect.minY)
                  * scaleY))
          image = overlay.composited(over: image)
        }
      }
      image = image.cropped(to: outputBounds)
      let context = CIContext(options: [
        .cacheIntermediates: false,
        .workingColorSpace: working, .outputColorSpace: colorSpace,
      ])
      var top = 0
      while top < layout.height {
        if Task.isCancelled { throw ImageCaptureFailure.cancelled }
        let rows = min(bandRows, layout.height - top)
        let destination = CIRenderDestination(
          bitmapData: raster.pointer.advanced(by: top * layout.rowBytes),
          width: layout.width, height: rows, bytesPerRow: layout.rowBytes,
          format: color.isHDR ? .RGB10 : .RGBA8)
        destination.colorSpace = colorSpace
        destination.alphaMode = color.isHDR ? .none : .premultiplied
        let band = CGRect(
          x: 0, y: layout.height - top - rows, width: layout.width, height: rows)
        do {
          _ = try context.startTask(
            toRender: image, from: band, to: destination, at: .zero
          ).waitUntilCompleted()
        } catch { throw ImageCaptureFailure.encodingFailed }
        top += rows
      }
      let output = try raster.image(layout: layout, color: color, colorSpace: colorSpace)
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      let data = try encoding.map { encoding -> Data in
        if case .heif(let quality) = encoding, !customConversion {
          return try ImageEncoder.encodeHEIF(
            image, context: context, color: color, colorSpace: colorSpace,
            quality: quality, capacity: capacity, lease: source.lease)
        }
        if customConversion {
          // Keep the signed or PQ conversion in the bounded raster bands. Feeding
          // that processor graph to the encoder also materializes a full RGBAh frame.
          context.clearCaches()
        }
        return try ImageEncoder.encode(
          output, encoding: encoding, capacity: capacity, lease: source.lease)
      }
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      // The YUV copy and working memory end with this job; the result keeps the
      // raster and the encoded bytes.
      try source.lease.adjust(to: layout.byteCount + (data?.count ?? 0))
      return CapturedImage(
        image: output, encodedData: data, encoding: encoding,
        metadata: CapturedImageMetadata(
          identity: source.identity,
          output: source.output, frameEvidence: source.frameEvidence,
          captionStatus: source.captionStatus,
          videoObservation: source.videoObservation,
          captionObservation: source.captionObservation,
          pixelWidth: layout.width, pixelHeight: layout.height,
          sourceVideoMetadata: sourceMetadata,
          colorInterpretation: interpretation,
          cleanAperture: sourceAperture, outputColor: color), captions: source.captions)
    }
  }
  static func copy(
    _ observed: ObservedVideo, captions: AppliedCaptionSnapshot?,
    captionObservation: VideoObservationStamp? = nil, budget: PresentationBudget,
    captionStatus: ImageCaptureCaptionStatus? = nil
  ) throws -> DisplayImageSource {
    // The copy is of the sample; the displayed buffer differs when it was mapped for
    // an SDR screen.
    let estimate = videoSampleCopyEstimate(
      CMSampleBufferGetImageBuffer(observed.sample) ?? observed.pixelBuffer)
    let lease = try budget.reserve(bytes: estimate)
    var copied: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_copy_video_sample(observed.sample, nil, estimate, &copied, &bytes)
    guard status == KIRINO_OK, let sample = copied?.takeRetainedValue(),
      let pixel = CMSampleBufferGetImageBuffer(sample)
    else {
      throw status == KIRINO_LIMIT || status == KIRINO_NO_MEMORY
        ? ImageCaptureFailure.limit
        : ImageCaptureFailure.unsupportedPixelFormat
    }
    try lease.adjust(to: bytes)
    CVBufferSetAttachment(pixel, PresentationLease.attachmentKey, lease, .shouldNotPropagate)
    return DisplayImageSource(
      sample: sample, pixelBuffer: pixel, observed: observed,
      captions: captions, captionObservation: captionObservation, lease: lease,
      captionStatus: captionStatus)
  }

}
