// SPDX-License-Identifier: MPL-2.0
import CoreVideo
import Foundation
import Metal

enum HLGMappingFailure: Error, Sendable, Equatable {
  case unsupportedPixelFormat, gpuUnavailable, gpuFailure
}

private struct YUVCoding {
  let codeScale, multiplier, maximum: Float
  let full: UInt32
  let ten: Bool
  init?(_ format: OSType) {
    ten =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    let fullRange =
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    guard ten || fullRange || format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
    else { return nil }
    codeScale = ten ? 65535 / 64 : 255
    multiplier = ten ? 4 : 1
    maximum = ten ? 1023 : 255
    full = fullRange ? 1 : 0
  }
}

private struct HLGToSDRParameters {
  let source, destination: (Float, Float, Float, UInt32)
  init(_ source: YUVCoding, _ destination: YUVCoding) {
    self.source = (source.codeScale, source.multiplier, source.maximum, source.full)
    self.destination = (
      destination.codeScale, destination.multiplier, destination.maximum, destination.full
    )
  }
}

/// Maps HLG 4:2:0 YUV to SDR YUV with the fixed curve of the BS4K/BS8K design §6.4.
/// The destination may be the source buffer itself, or a buffer of the same size in
/// another 4:2:0 format.
final class HLGToSDRMapper: @unchecked Sendable {
  private static let made = Result { try HLGToSDRMapper() }
  static func shared() throws -> HLGToSDRMapper { try made.get() }

  private let device: any MTLDevice
  private let queue: any MTLCommandQueue
  private let pipeline: any MTLComputePipelineState
  private init() throws {
    guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue()
    else { throw HLGMappingFailure.gpuUnavailable }
    guard
      let url = Bundle.module.url(
        forResource: "HLGToSDR", withExtension: "metal", subdirectory: "Shaders"),
      let library = try? device.makeLibrary(
        source: String(contentsOf: url, encoding: .utf8), options: nil),
      let function = library.makeFunction(name: "hlg_to_sdr")
    else { throw HLGMappingFailure.gpuFailure }
    self.device = device
    self.queue = queue
    pipeline = try device.makeComputePipelineState(function: function)
  }

  func map(_ source: CVPixelBuffer, into destination: CVPixelBuffer) throws {
    let (command, textures) = try encode(source, into: destination)
    command.commit()
    command.waitUntilCompleted()
    textures.release()
    guard command.status == .completed else { throw HLGMappingFailure.gpuFailure }
    Self.tagSDR(destination, from: source)
  }

  /// Textures for a buffer that is mapped into again and again. Making them once saves
  /// the kernel work of making the surface GPU-resident at every submission; they keep
  /// the surface in use for as long as they live.
  struct Planes: @unchecked Sendable {
    fileprivate let textures: [any MTLTexture]
  }
  func planes(of pixel: CVPixelBuffer) throws -> Planes {
    guard let surface = CVPixelBufferGetIOSurface(pixel)?.takeUnretainedValue(),
      let coding = YUVCoding(CVPixelBufferGetPixelFormatType(pixel))
    else { throw HLGMappingFailure.unsupportedPixelFormat }
    return Planes(
      textures: try (0..<2).map { plane in
        let descriptor = MTLTextureDescriptor.texture2DDescriptor(
          pixelFormat: plane == 0
            ? (coding.ten ? .r16Unorm : .r8Unorm) : (coding.ten ? .rg16Unorm : .rg8Unorm),
          width: CVPixelBufferGetWidthOfPlane(pixel, plane),
          height: CVPixelBufferGetHeightOfPlane(pixel, plane), mipmapped: false)
        descriptor.usage = [.shaderRead, .shaderWrite]
        descriptor.storageMode = .shared
        guard
          let texture = device.makeTexture(
            descriptor: descriptor, iosurface: surface, plane: plane)
        else { throw HLGMappingFailure.gpuFailure }
        return texture
      })
  }

  /// Waits for the GPU without holding a thread.
  func map(_ source: CVPixelBuffer, into destination: CVPixelBuffer, planes: Planes? = nil)
    async throws
  {
    let (command, textures) = try encode(source, into: destination, planes: planes)
    let completed = await withCheckedContinuation { continuation in
      command.addCompletedHandler { continuation.resume(returning: $0.status == .completed) }
      command.commit()
    }
    textures.release()
    guard completed else { throw HLGMappingFailure.gpuFailure }
    Self.tagSDR(destination, from: source)
  }

  /// Textures made from the buffers' IOSurfaces keep the surfaces in use, which stops a
  /// pool from reusing them, until the cache that made them is flushed.
  private final class PlaneTextures {
    let cache: CVMetalTextureCache
    var references: [CVMetalTexture] = []
    init(cache: CVMetalTextureCache) { self.cache = cache }
    func release() {
      references.removeAll()
      CVMetalTextureCacheFlush(cache, 0)
    }
  }

  private func encode(
    _ source: CVPixelBuffer, into destination: CVPixelBuffer, planes prepared: Planes? = nil
  ) throws -> (any MTLCommandBuffer, PlaneTextures) {
    guard let input = YUVCoding(CVPixelBufferGetPixelFormatType(source)),
      let output = YUVCoding(CVPixelBufferGetPixelFormatType(destination)),
      CVPixelBufferGetWidth(destination) == CVPixelBufferGetWidth(source),
      CVPixelBufferGetHeight(destination) == CVPixelBufferGetHeight(source)
    else { throw HLGMappingFailure.unsupportedPixelFormat }
    var parameters = HLGToSDRParameters(input, output)
    var cache: CVMetalTextureCache?
    guard CVMetalTextureCacheCreate(nil, nil, device, nil, &cache) == kCVReturnSuccess,
      let cache
    else { throw HLGMappingFailure.gpuFailure }
    let planes = PlaneTextures(cache: cache)
    func texture(_ pixel: CVPixelBuffer, plane: Int, ten: Bool) throws -> any MTLTexture {
      let pixelFormat: MTLPixelFormat =
        plane == 0 ? (ten ? .r16Unorm : .r8Unorm) : (ten ? .rg16Unorm : .rg8Unorm)
      var reference: CVMetalTexture?
      guard
        CVMetalTextureCacheCreateTextureFromImage(
          nil, cache, pixel, nil, pixelFormat,
          CVPixelBufferGetWidthOfPlane(pixel, plane),
          CVPixelBufferGetHeightOfPlane(pixel, plane), plane, &reference)
          == kCVReturnSuccess,
        let reference, let texture = CVMetalTextureGetTexture(reference)
      else { throw HLGMappingFailure.gpuFailure }
      planes.references.append(reference)
      return texture
    }
    let textures =
      try [texture(source, plane: 0, ten: input.ten), texture(source, plane: 1, ten: input.ten)]
      + (try prepared?.textures ?? [
        texture(destination, plane: 0, ten: output.ten),
        texture(destination, plane: 1, ten: output.ten),
      ])
    guard let command = queue.makeCommandBuffer(),
      let encoder = command.makeComputeCommandEncoder()
    else { throw HLGMappingFailure.gpuFailure }
    encoder.setComputePipelineState(pipeline)
    encoder.setTextures(textures, range: 0..<4)
    encoder.setBytes(&parameters, length: MemoryLayout<HLGToSDRParameters>.stride, index: 0)
    let width = pipeline.threadExecutionWidth
    encoder.dispatchThreads(
      MTLSize(width: textures[1].width, height: textures[1].height, depth: 1),
      threadsPerThreadgroup: MTLSize(
        width: width, height: max(1, pipeline.maxTotalThreadsPerThreadgroup / width),
        depth: 1))
    encoder.endEncoding()
    return (command, planes)
  }

  private static func tagSDR(_ pixel: CVPixelBuffer, from source: CVPixelBuffer) {
    if pixel !== source { CVBufferPropagateAttachments(source, pixel) }
    CVBufferSetAttachment(
      pixel, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
      .shouldPropagate)
    CVBufferSetAttachment(
      pixel, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
      .shouldPropagate)
    CVBufferSetAttachment(
      pixel, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
      .shouldPropagate)
    for key in [
      kCVImageBufferContentLightLevelInfoKey, kCVImageBufferMasteringDisplayColorVolumeKey,
      kCVImageBufferAmbientViewingEnvironmentKey, kCVImageBufferCGColorSpaceKey,
    ] {
      CVBufferRemoveAttachment(pixel, key)
    }
    let key = "org.libkirino.video-format" as CFString
    if let raw = CVBufferCopyAttachment(pixel, key, nil) as? [String: NSNumber] {
      var updated = raw
      updated["primaries"] = 1
      updated["transfer"] = 13
      updated["matrix"] = 1
      updated["range"] = YUVCoding(CVPixelBufferGetPixelFormatType(pixel))?.full == 1 ? 2 : 1
      CVBufferSetAttachment(pixel, key, updated as CFDictionary, .shouldPropagate)
    }
  }
}
