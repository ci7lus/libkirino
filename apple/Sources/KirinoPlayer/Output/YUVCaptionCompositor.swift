// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import Metal

enum YUVCompositionFailure: Error, Sendable, Equatable {
  case unsupportedPixelFormat, unsupportedColorMetadata, resourceLimit, gpuUnavailable,
    gpuFailure, cancelled
}
struct CompositedVideo: @unchecked Sendable {
  let sample: CMSampleBuffer
  let identity: PresentationIdentity
  let captions: AppliedCaptionSnapshot
  let gpuSeconds: Double?
  let textures: [YUVTextureDescription]
}
struct YUVTextureDescription: Sendable, Codable {
  let purpose: String
  let width, height: Int
  let pixelFormat: UInt
}

private final class YUVPipelines: @unchecked Sendable {
  let device: any MTLDevice
  let queue: any MTLCommandQueue
  let y, uv: any MTLComputePipelineState
  init() throws {
    guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue()
    else {
      throw YUVCompositionFailure.gpuUnavailable
    }
    guard
      let url = Bundle.module.url(
        forResource: "YUVCaption", withExtension: "metal", subdirectory: "Shaders")
    else {
      throw YUVCompositionFailure.gpuFailure
    }
    let library = try device.makeLibrary(
      source: String(contentsOf: url, encoding: .utf8), options: nil)
    guard let y = library.makeFunction(name: "caption_luma"),
      let uv = library.makeFunction(name: "caption_chroma")
    else {
      throw YUVCompositionFailure.gpuFailure
    }
    self.device = device
    self.queue = queue
    self.y = try device.makeComputePipelineState(function: y)
    self.uv = try device.makeComputePipelineState(function: uv)
  }
}

private struct CaptionYUVParameters {
  let y, cb, cr, offsets: SIMD4<Float>
  /// Chroma phase in luma pixels, a caption-present flag and the transfer: 0 uses the sRGB
  /// codes as they are, 1 re-encodes them for other primaries, 2 encodes them as HLG.
  let layout: SIMD4<Float>
  /// Source luma dimensions (zero for a direct read) and source chroma phase.
  let source: SIMD4<Float>
  /// Linear BT.709 to the video's primaries, one row each.
  let red, green, blue: SIMD4<Float>
}
private final class YUVGPUResources: @unchecked Sendable {
  let source, destination: CMSampleBuffer
  let cache: CVMetalTextureCache
  let textures: [CVMetalTexture]
  let overlay: any MTLBuffer
  let overlayTexture: any MTLTexture
  let reservation: PresentationLease
  init(
    source: CMSampleBuffer, destination: CMSampleBuffer, cache: CVMetalTextureCache,
    textures: [CVMetalTexture], overlay: any MTLBuffer, overlayTexture: any MTLTexture,
    reservation: PresentationLease
  ) {
    self.source = source
    self.destination = destination
    self.cache = cache
    self.textures = textures
    self.overlay = overlay
    self.overlayTexture = overlayTexture
    self.reservation = reservation
  }
}

final class YUVCaptionCompositor: @unchecked Sendable {
  private static let initialization = Task.detached { try YUVPipelines() }
  private let pipelines: YUVPipelines
  private let outputBudget: PresentationBudget
  private let gpuBudget: PresentationBudget
  private let afterGPU: @Sendable () async throws -> Void
  private let beforeEncode: @Sendable (any MTLCommandBuffer) -> Void
  var outputUsage: PresentationBudget.Usage { outputBudget.usage }
  var gpuUsage: PresentationBudget.Usage { gpuBudget.usage }
  private init(
    pipelines: YUVPipelines, outputBudget: PresentationBudget?, outputLimit: Int, gpuLimit: Int,
    beforeEncode: @escaping @Sendable (any MTLCommandBuffer) -> Void,
    afterGPU: @escaping @Sendable () async throws -> Void
  ) {
    self.pipelines = pipelines
    self.outputBudget =
      outputBudget ?? PresentationBudget(maxOwners: 256, maxBytes: outputLimit)
    gpuBudget = PresentationBudget(maxOwners: 2, maxBytes: gpuLimit)
    self.afterGPU = afterGPU
    self.beforeEncode = beforeEncode
  }
  static func make(
    outputBudget: PresentationBudget? = nil,
    outputLimit: Int = 64 * 1024 * 1024, gpuLimit: Int = 128 * 1024 * 1024,
    beforeEncode: @escaping @Sendable (any MTLCommandBuffer) -> Void = { _ in },
    afterGPU: @escaping @Sendable () async throws -> Void = {}
  ) async throws -> YUVCaptionCompositor {
    try await YUVCaptionCompositor(
      pipelines: initialization.value, outputBudget: outputBudget, outputLimit: outputLimit,
      gpuLimit: gpuLimit, beforeEncode: beforeEncode, afterGPU: afterGPU)
  }

  func compose(
    sample: CMSampleBuffer, identity: PresentationIdentity,
    captions: AppliedCaptionSnapshot, target: CaptionTarget? = nil
  ) async throws -> CompositedVideo {
    if Task.isCancelled { throw YUVCompositionFailure.cancelled }
    guard let source = CMSampleBufferGetImageBuffer(sample),
      CVPixelBufferGetPlaneCount(source) == 2
    else {
      throw YUVCompositionFailure.unsupportedPixelFormat
    }
    let nativeWidth = CVPixelBufferGetWidth(source)
    let nativeHeight = CVPixelBufferGetHeight(source)
    guard nativeWidth > 0, nativeHeight > 0, PiPVideoBranch.supports(source) else {
      throw YUVCompositionFailure.unsupportedPixelFormat
    }
    // Only low-resolution burn-in changes the coded buffer. In particular, an
    // anamorphic HD video keeps its SAR even when the caption canvas is wider.
    let enlarged = target.flatMap { Int($0.pixelHeight) > nativeHeight ? $0 : nil }
    if captions.image == nil, enlarged == nil {
      return CompositedVideo(
        sample: try Self.share(sample, pixel: source), identity: identity,
        captions: captions, gpuSeconds: nil, textures: [])
    }
    let width = enlarged.map { Int($0.pixelWidth) } ?? nativeWidth
    let height = enlarged.map { Int($0.pixelHeight) } ?? nativeHeight
    guard (1...PiPVideoBranch.maximumWidth).contains(width),
      (1...PiPVideoBranch.maximumHeight).contains(height)
    else {
      throw YUVCompositionFailure.resourceLimit
    }
    let image = captions.image
    let rowBytes = image == nil ? 256 : ((width * 4 + 255) / 256) * 256
    let allocationBytes =
      ((rowBytes * (image == nil ? 1 : height) + MemoryLayout<CaptionYUVParameters>.stride + 16383)
        / 16384)
      * 16384
    let gpuLease: PresentationLease
    do { gpuLease = try gpuBudget.reserve(bytes: allocationBytes) } catch {
      throw YUVCompositionFailure.resourceLimit
    }
    let parameters = try Self.parameters(source, scaled: enlarged != nil, hasCaption: image != nil)
    let destination = try autoreleasepool {
      try makeDestination(sample, source: source, width: width, height: height)
    }
    let (command, resources) = try autoreleasepool {
      try encode(
        source: sample, destination: destination, image: image,
        parameters: parameters, rowBytes: rowBytes, allocationBytes: allocationBytes,
        reservation: gpuLease)
    }
    let afterGPU = afterGPU
    try await withCheckedThrowingContinuation {
      (continuation: CheckedContinuation<Void, Error>) in
      command.addCompletedHandler { completed in
        let succeeded = completed.status == .completed
        Task {
          defer { withExtendedLifetime(resources) {} }
          do {
            guard succeeded else { throw YUVCompositionFailure.gpuFailure }
            try await afterGPU()
            continuation.resume()
          } catch { continuation.resume(throwing: error) }
        }
      }
      command.commit()
    }
    if Task.isCancelled { throw YUVCompositionFailure.cancelled }
    let elapsed =
      command.gpuEndTime > command.gpuStartTime
      ? command.gpuEndTime - command.gpuStartTime : nil
    let names = ["sourceY", "destinationY", "sourceUV", "destinationUV"]
    let textureDescriptions =
      resources.textures.enumerated().compactMap {
        index, reference -> YUVTextureDescription? in
        guard let texture = CVMetalTextureGetTexture(reference) else { return nil }
        return YUVTextureDescription(
          purpose: names[index], width: texture.width,
          height: texture.height, pixelFormat: texture.pixelFormat.rawValue)
      } + [
        YUVTextureDescription(
          purpose: "captionRGBA", width: resources.overlayTexture.width,
          height: resources.overlayTexture.height,
          pixelFormat: resources.overlayTexture.pixelFormat.rawValue)
      ]
    return CompositedVideo(
      sample: destination, identity: identity, captions: captions,
      gpuSeconds: elapsed, textures: textureDescriptions)
  }

  private static func parameters(_ pixel: CVPixelBuffer, scaled: Bool, hasCaption: Bool) throws
    -> CaptionYUVParameters
  {
    let format = CVPixelBufferGetPixelFormatType(pixel)
    let ten =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    let full =
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    guard ten || full || format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange else {
      throw YUVCompositionFailure.unsupportedPixelFormat
    }
    let top =
      CVBufferCopyAttachment(pixel, kCVImageBufferChromaLocationTopFieldKey, nil) as? String
    let bottom =
      CVBufferCopyAttachment(pixel, kCVImageBufferChromaLocationBottomFieldKey, nil)
      as? String
    let phases: [CFString: SIMD2<Float>] = [
      kCVImageBufferChromaLocation_Left: [0, 0.5],
      kCVImageBufferChromaLocation_Center: [0.5, 0.5],
      kCVImageBufferChromaLocation_TopLeft: [0, 0],
      kCVImageBufferChromaLocation_Top: [0.5, 0],
      kCVImageBufferChromaLocation_BottomLeft: [0, 1],
      kCVImageBufferChromaLocation_Bottom: [0.5, 1],
    ]
    let location = top ?? bottom ?? kCVImageBufferChromaLocation_Left as String
    guard let phase = phases[location as CFString],
      bottom == nil || bottom == location
    else { throw YUVCompositionFailure.unsupportedColorMetadata }
    let source: SIMD4<Float> =
      scaled
      ? SIMD4(
        Float(CVPixelBufferGetWidth(pixel)), Float(CVPixelBufferGetHeight(pixel)), phase.x, phase.y)
      : .zero
    let packing: Float = ten ? 65535 / 64 : 255
    guard hasCaption else {
      // Interpolation operates directly on YUV codes, even with unknown color tags.
      return CaptionYUVParameters(
        y: .zero, cb: .zero, cr: .zero, offsets: [0, 0, packing, ten ? 1023 : 255],
        layout: .zero, source: source, red: .zero, green: .zero, blue: .zero)
    }
    guard let color = try? ImageVideoMetadata.resolveColor(pixel) else {
      throw YUVCompositionFailure.unsupportedColorMetadata
    }
    var coefficients = KirinoVideoYCbCrCoefficients()
    guard
      kirino_video_ycbcr_coefficients(
        color.matrix, color.range, ten ? 10 : 8, &coefficients) == KIRINO_OK
    else { throw YUVCompositionFailure.unsupportedColorMetadata }
    let pq = color.transfer == 16
    let hlg = color.transfer == 18
    let wide = color.primaries == 9
    var gamut = KirinoVideoColorMatrix()
    guard kirino_video_linear_gamut(1, wide ? 9 : 1, &gamut) == KIRINO_OK else {
      throw YUVCompositionFailure.unsupportedColorMetadata
    }
    let matrix = coefficients.rgb_to_ycbcr
    return CaptionYUVParameters(
      y: SIMD4(matrix.row0.x, matrix.row0.y, matrix.row0.z, coefficients.y_span),
      cb: SIMD4(matrix.row1.x, matrix.row1.y, matrix.row1.z, coefficients.chroma_span),
      cr: SIMD4(matrix.row2.x, matrix.row2.y, matrix.row2.z, 0),
      offsets: SIMD4(
        coefficients.y_offset, coefficients.chroma_center,
        packing, coefficients.code_max),
      layout: SIMD4(
        scaled ? 0.5 : phase.x, scaled ? 0.5 : phase.y, 1,
        pq ? 3 : hlg ? 2 : wide ? 1 : 0),
      source: source,
      red: [gamut.row0.x, gamut.row0.y, gamut.row0.z, 0],
      green: [gamut.row1.x, gamut.row1.y, gamut.row1.z, 0],
      blue: [gamut.row2.x, gamut.row2.y, gamut.row2.z, 0])
  }

  /// A sample with the input's buffer, timing and format but attachments of its own.
  static func share(_ sample: CMSampleBuffer, pixel: CVPixelBuffer) throws
    -> CMSampleBuffer
  {
    var described: CMVideoFormatDescription?
    guard
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescriptionOut: &described) == noErr,
      let description = described
    else { throw YUVCompositionFailure.unsupportedPixelFormat }
    var timing = CMSampleTimingInfo(
      duration: CMSampleBufferGetDuration(sample),
      presentationTimeStamp: CMSampleBufferGetPresentationTimeStamp(sample),
      decodeTimeStamp: CMSampleBufferGetDecodeTimeStamp(sample))
    var result: CMSampleBuffer?
    guard
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescription: description,
        sampleTiming: &timing, sampleBufferOut: &result) == noErr,
      let result
    else { throw YUVCompositionFailure.gpuFailure }
    return result
  }

  private func makeDestination(
    _ sample: CMSampleBuffer, source: CVPixelBuffer,
    width: Int, height: Int
  ) throws -> CMSampleBuffer {
    let dimensions = CMVideoDimensions(width: Int32(width), height: Int32(height))
    let estimate = videoSampleCopyEstimate(source, destination: dimensions)
    let lease: PresentationLease
    do { lease = try outputBudget.reserve(bytes: estimate) } catch {
      throw YUVCompositionFailure.resourceLimit
    }
    var raw: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_create_video_destination(
      sample, dimensions, estimate, &raw, &bytes)
    guard status == KIRINO_OK, let result = raw?.takeRetainedValue(),
      let pixel = CMSampleBufferGetImageBuffer(result)
    else {
      throw status == KIRINO_LIMIT || status == KIRINO_AGAIN || status == KIRINO_NO_MEMORY
        ? YUVCompositionFailure.resourceLimit : .unsupportedPixelFormat
    }
    do { try lease.adjust(to: bytes) } catch { throw YUVCompositionFailure.resourceLimit }
    CVBufferSetAttachment(pixel, PresentationLease.attachmentKey, lease, .shouldNotPropagate)
    return result
  }

  private func encode(
    source: CMSampleBuffer, destination: CMSampleBuffer, image: CaptionImage?,
    parameters: CaptionYUVParameters, rowBytes: Int, allocationBytes: Int,
    reservation: PresentationLease
  ) throws
    -> (any MTLCommandBuffer, YUVGPUResources)
  {
    guard let input = CMSampleBufferGetImageBuffer(source),
      let output = CMSampleBufferGetImageBuffer(destination)
    else {
      throw YUVCompositionFailure.unsupportedPixelFormat
    }
    // Keep a one-texel binding during caption gaps. The scale-only path never
    // reads the overlay or builds a full-size transparent RGBA surface.
    let width = image == nil ? 1 : CVPixelBufferGetWidth(output)
    let height = image == nil ? 1 : CVPixelBufferGetHeight(output)
    guard
      let buffer = pipelines.device.makeBuffer(
        length: allocationBytes, options: .storageModeShared)
    else { throw YUVCompositionFailure.gpuFailure }
    do { try reservation.adjust(to: buffer.allocatedSize) } catch {
      throw YUVCompositionFailure.resourceLimit
    }
    if let image {
      guard let colorSpace = CGColorSpace(name: CGColorSpace.sRGB),
        let context = CGContext(
          data: buffer.contents(), width: width, height: height, bitsPerComponent: 8,
          bytesPerRow: rowBytes, space: colorSpace,
          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
            | CGBitmapInfo.byteOrder32Big.rawValue),
        image.size.width > 0, image.size.height > 0
      else { throw YUVCompositionFailure.gpuFailure }
      memset(buffer.contents(), 0, rowBytes * height)
      context.scaleBy(
        x: CGFloat(width) / image.size.width, y: CGFloat(height) / image.size.height)
      context.interpolationQuality = .none
      for region in image.regions {
        context.draw(
          region.image,
          in: CGRect(
            x: region.rect.minX,
            y: image.size.height - region.rect.maxY,
            width: region.rect.width, height: region.rect.height))
      }
      context.flush()
    }
    var parameters = parameters
    withUnsafeBytes(of: &parameters) { bytes in
      buffer.contents().advanced(by: rowBytes * height).copyMemory(
        from: bytes.baseAddress!, byteCount: bytes.count)
    }
    let descriptor = MTLTextureDescriptor.texture2DDescriptor(
      pixelFormat: .rgba8Unorm, width: width, height: height, mipmapped: false)
    descriptor.usage = .shaderRead
    descriptor.storageMode = .shared
    guard
      let overlay = buffer.makeTexture(
        descriptor: descriptor, offset: 0, bytesPerRow: rowBytes),
      let command = pipelines.queue.makeCommandBuffer()
    else { throw YUVCompositionFailure.gpuFailure }
    var cache: CVMetalTextureCache?
    guard
      CVMetalTextureCacheCreate(nil, nil, pipelines.device, nil, &cache) == kCVReturnSuccess,
      let cache
    else { throw YUVCompositionFailure.gpuFailure }
    var references: [CVMetalTexture] = []
    beforeEncode(command)
    let ten =
      CVPixelBufferGetPixelFormatType(input)
      == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || CVPixelBufferGetPixelFormatType(input)
        == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    func texture(_ pixel: CVPixelBuffer, plane: Int) throws -> any MTLTexture {
      let format: MTLPixelFormat =
        plane == 0 ? (ten ? .r16Unorm : .r8Unorm) : (ten ? .rg16Unorm : .rg8Unorm)
      var reference: CVMetalTexture?
      let attributes =
        [kCVMetalTextureUsage: MTLTextureUsage.shaderRead.union(.shaderWrite).rawValue]
        as CFDictionary
      guard
        CVMetalTextureCacheCreateTextureFromImage(
          nil, cache, pixel, attributes, format,
          CVPixelBufferGetWidthOfPlane(pixel, plane),
          CVPixelBufferGetHeightOfPlane(pixel, plane), plane, &reference)
          == kCVReturnSuccess,
        let reference, let texture = CVMetalTextureGetTexture(reference)
      else { throw YUVCompositionFailure.gpuFailure }
      references.append(reference)
      return texture
    }
    for plane in 0..<2 {
      let pipeline = plane == 0 ? pipelines.y : pipelines.uv
      let inputTexture = try texture(input, plane: plane)
      let outputTexture = try texture(output, plane: plane)
      guard let encoder = command.makeComputeCommandEncoder() else {
        throw YUVCompositionFailure.gpuFailure
      }
      encoder.setComputePipelineState(pipeline)
      encoder.setTexture(inputTexture, index: 0)
      encoder.setTexture(overlay, index: 1)
      encoder.setTexture(outputTexture, index: 2)
      encoder.setBuffer(buffer, offset: rowBytes * height, index: 0)
      let threadWidth = pipeline.threadExecutionWidth
      encoder.dispatchThreads(
        MTLSize(width: outputTexture.width, height: outputTexture.height, depth: 1),
        threadsPerThreadgroup: MTLSize(
          width: threadWidth,
          height: max(1, pipeline.maxTotalThreadsPerThreadgroup / threadWidth), depth: 1))
      encoder.endEncoding()
    }
    return (
      command,
      YUVGPUResources(
        source: source, destination: destination, cache: cache,
        textures: references, overlay: buffer, overlayTexture: overlay,
        reservation: reservation)
    )
  }
}
