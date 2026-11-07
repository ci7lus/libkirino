// SPDX-License-Identifier: MPL-2.0
import CoreVideo
import Foundation
import Metal

enum HLGMappingFailure: Error, Sendable, Equatable {
  case unsupportedPixelFormat, gpuUnavailable, gpuFailure
}

private struct HLGToSDRParameters {
  let codeScale, multiplier, maximum: Float
  let full: UInt32
}

/// Maps HLG 4:2:0 YUV to SDR YUV with the fixed curve of the BS4K/BS8K design §6.4.
/// The destination may be the source buffer itself.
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
    let format = CVPixelBufferGetPixelFormatType(source)
    let ten =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    let full =
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    guard ten || full || format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      CVPixelBufferGetPixelFormatType(destination) == format,
      CVPixelBufferGetWidth(destination) == CVPixelBufferGetWidth(source),
      CVPixelBufferGetHeight(destination) == CVPixelBufferGetHeight(source)
    else { throw HLGMappingFailure.unsupportedPixelFormat }
    var parameters = HLGToSDRParameters(
      codeScale: ten ? 65535 / 64 : 255, multiplier: ten ? 4 : 1,
      maximum: ten ? 1023 : 255, full: full ? 1 : 0)
    var cache: CVMetalTextureCache?
    guard CVMetalTextureCacheCreate(nil, nil, device, nil, &cache) == kCVReturnSuccess,
      let cache
    else { throw HLGMappingFailure.gpuFailure }
    var references: [CVMetalTexture] = []
    func texture(_ pixel: CVPixelBuffer, plane: Int) throws -> any MTLTexture {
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
      references.append(reference)
      return texture
    }
    let textures = try [
      texture(source, plane: 0), texture(source, plane: 1),
      texture(destination, plane: 0), texture(destination, plane: 1),
    ]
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
    command.commit()
    command.waitUntilCompleted()
    withExtendedLifetime(references) {}
    guard command.status == .completed else { throw HLGMappingFailure.gpuFailure }
    Self.tagSDR(destination)
  }

  private static func tagSDR(_ pixel: CVPixelBuffer) {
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
      kCVImageBufferAmbientViewingEnvironmentKey,
    ] {
      CVBufferRemoveAttachment(pixel, key)
    }
    let key = "org.libkirino.video-format" as CFString
    if let raw = CVBufferCopyAttachment(pixel, key, nil) as? [String: NSNumber] {
      var updated = raw
      updated["primaries"] = 1
      updated["transfer"] = 13
      updated["matrix"] = 1
      CVBufferSetAttachment(pixel, key, updated as CFDictionary, .shouldPropagate)
    }
  }
}
