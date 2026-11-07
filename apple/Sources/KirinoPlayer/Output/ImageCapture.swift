// SPDX-License-Identifier: MPL-2.0
import CoreImage
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

enum ImageCapture {
  static let bandRows = 256
  /// Peak footprint beyond the raster, measured per capture in a fresh process on
  /// Apple M1 Pro (ImageCaptureFootprintTests): PNG/JPEG about 16 MiB at 8K;
  /// CoreImage HEIF 7.1 (4K) and 5.7 (8K) bytes per pixel for HLG, 4.1 and 3.1
  /// for sRGB. Bands finish before encoding starts, so the larger one counts.
  static func workBytes(
    layout: ImageOutputLayout, color: ImageOutputColor, bandRows: Int,
    encoding: ImageEncoding?
  ) -> Int {
    let pixels = layout.width * layout.height
    let band = layout.width * min(bandRows, layout.height) * 24
    switch encoding {
    case nil: return band
    case .png, .jpeg: return band + pixels / 4
    case .heif: return max(band, pixels * (color == .hlg ? 7 : 4) + 16 * 1024 * 1024)
    }
  }
  static func render(
    _ source: DisplayImageSource, dynamicRange: ImageDynamicRange = .source,
    encoding requested: ImageEncoding?, hlgEncoding: HLGImageEncoding? = nil,
    bandRows: Int = ImageCapture.bandRows
  ) throws -> CapturedImage {
    return try autoreleasepool {
      let request = ImageCaptureRequest(
        dynamicRange: dynamicRange, encoding: requested, hlgEncoding: hlgEncoding)
      try request.validate()
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      let pixel = source.pixelBuffer
      let (video, numerator, denominator) = try ImageVideoMetadata.read(pixel)
      let color: ImageOutputColor =
        video.transferCharacteristics != 18
        ? .sRGB
        : dynamicRange == .sdr ? .sRGBMappedFromHLG : .hlg
      let encoding = try request.encoding(for: color)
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
      let layout = try ImageOutputLayout.make(
        aperture: aperture,
        sarNumerator: numerator, sarDenominator: denominator)
      let capacity = encoding == nil ? 0 : ImageEncoder.capacity(for: layout)
      try source.lease.adjust(
        to: CVPixelBufferGetDataSize(pixel) + layout.byteCount
          + workBytes(
            layout: layout, color: color, bandRows: bandRows, encoding: encoding))
      guard let sRGB = CGColorSpace(name: CGColorSpace.sRGB),
        let colorSpace =
          color == .hlg ? CGColorSpace(name: CGColorSpace.itur_2100_HLG) : sRGB,
        let working =
          color == .hlg ? CGColorSpace(name: CGColorSpace.extendedLinearSRGB) : sRGB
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
      var image = CIImage(cvPixelBuffer: pixel)
      if !source.captionsAreBurned, let captions = source.captions?.image,
        captions.size.width > 0,
        captions.size.height > 0
      {
        let videoRect: CGRect
        if let target = source.captions?.geometry?.target {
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
        let scaleX = bounds.width / videoRect.width
        let scaleY = bounds.height / videoRect.height
        for region in captions.regions {
          let overlay = CIImage(cgImage: region.image, options: [.colorSpace: sRGB])
            .transformed(
              by: CGAffineTransform(
                scaleX: region.rect.width * scaleX / Double(region.image.width),
                y: region.rect.height * scaleY / Double(region.image.height))
            )
            .transformed(
              by: CGAffineTransform(
                translationX: (region.rect.minX - videoRect.minX) * scaleX,
                y: bounds.height - (region.rect.maxY - videoRect.minY) * scaleY))
          image = overlay.composited(over: image)
        }
      }
      let crop = CGRect(
        x: aperture.minX, y: bounds.height - aperture.maxY,
        width: aperture.width, height: aperture.height)
      image = image.cropped(to: crop)
        .transformed(by: CGAffineTransform(translationX: -crop.minX, y: -crop.minY))
        .transformed(
          by: CGAffineTransform(
            scaleX: Double(layout.width) / crop.width,
            y: Double(layout.height) / crop.height))
      let context = CIContext(options: [
        .cacheIntermediates: false,
        .workingColorSpace: working, .outputColorSpace: colorSpace,
      ])
      var top = 0
      while top < layout.height {
        let rows = min(bandRows, layout.height - top)
        let destination = CIRenderDestination(
          bitmapData: raster.pointer.advanced(by: top * layout.rowBytes),
          width: layout.width, height: rows, bytesPerRow: layout.rowBytes,
          format: color == .hlg ? .RGB10 : .RGBA8)
        destination.colorSpace = colorSpace
        destination.alphaMode = color == .hlg ? .none : .premultiplied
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
        if case .heif(let quality) = encoding {
          return try ImageEncoder.encodeHEIF(
            image, context: context, color: color, colorSpace: colorSpace,
            quality: quality, capacity: capacity, lease: source.lease)
        }
        return try ImageEncoder.encode(
          output, encoding: encoding, capacity: capacity, lease: source.lease)
      }
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      // The YUV copy and working memory end with this job; the result keeps the
      // raster and the encoded bytes.
      try source.lease.adjust(to: layout.byteCount + (data?.count ?? 0))
      return CapturedImage(
        image: output, encodedData: data,
        metadata: CapturedImageMetadata(
          identity: source.identity, output: source.output,
          videoObservation: source.videoObservation,
          captionObservation: source.captionObservation,
          pixelWidth: layout.width, pixelHeight: layout.height,
          sourceVideoMetadata: sourceMetadata,
          cleanAperture: sourceAperture, outputColor: color), captions: source.captions)
    }
  }
  static func copy(
    _ observed: ObservedVideo, captions: AppliedCaptionSnapshot?,
    captionObservation: VideoObservationStamp? = nil, budget: PresentationBudget,
    captionsAreBurned: Bool = false
  ) throws -> DisplayImageSource {
    let estimate = videoSampleCopyEstimate(observed.pixelBuffer)
    let lease = try budget.reserve(bytes: estimate)
    var copied: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_copy_video_sample(observed.sample, nil, estimate, &copied, &bytes)
    guard status == KIRINO_OK, let sample = copied?.takeRetainedValue(),
      let pixel = CMSampleBufferGetImageBuffer(sample)
    else {
      throw status == KIRINO_LIMIT
        ? ImageCaptureFailure.limit
        : ImageCaptureFailure.unsupportedPixelFormat
    }
    try lease.adjust(to: bytes)
    CVBufferSetAttachment(pixel, PresentationLease.attachmentKey, lease, .shouldNotPropagate)
    return DisplayImageSource(
      sample: sample, pixelBuffer: pixel, observed: observed,
      captions: captions, captionObservation: captionObservation, lease: lease,
      captionsAreBurned: captionsAreBurned)
  }

  static func acquire(
    includeCaptions: Bool, mailbox: CaptionPresentationMailbox, budget: PresentationBudget,
    isCurrent: @Sendable () async -> Bool = { true },
    observe: @Sendable () async throws -> ObservedVideo
  ) async throws -> DisplayImageSource {
    for _ in 0..<2 {
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      let before = includeCaptions ? mailbox.captureSnapshot() : nil
      if before?.isApplying == true {
        await Task.yield()
        continue
      }
      if includeCaptions && before?.receipt == nil {
        throw ImageCaptureFailure.unavailable(.captionUnobserved)
      }
      let video = try await observe()
      guard await isCurrent() else { throw ImageCaptureFailure.stale }
      if let before, !mailbox.captureSnapshot().matches(before) { continue }
      if let receipt = before?.receipt {
        if let scope = receipt.identity?.scope {
          guard scope == video.identity.scope else { throw ImageCaptureFailure.stale }
        } else if receipt.scope.generation != video.identity.scope.generation {
          throw ImageCaptureFailure.unavailable(.captionUnobserved)
        }
      }
      let source = try await Task.detached {
        try copy(
          video, captions: before?.receipt?.identifying(video.identity),
          captionObservation: before?.stamp, budget: budget)
      }.value
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      guard await isCurrent() else { throw ImageCaptureFailure.stale }
      if let before, !mailbox.captureSnapshot().matches(before) { continue }
      return source
    }
    throw ImageCaptureFailure.unavailable(.captionApplying)
  }
}
