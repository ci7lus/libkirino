// SPDX-License-Identifier: MPL-2.0
import CoreImage
import CoreVideo
import KirinoAppleBridge
import Metal

final class CaptureSDRColorConverter: CIImageProcessorKernel {
  private struct Parameters {
    let coefficients: SIMD4<Float>
    let range: SIMD4<Float>
    let red, green, blue: SIMD4<Float>
    let chromaPhase: SIMD2<Float>
    let pq: UInt32
  }

  private struct Source {
    let buffer: CVPixelBuffer
    let y, uv: CVMetalTexture
    let parameters: Parameters
  }

  private struct GPU: Sendable {
    let device: any MTLDevice
    let pipeline: any MTLComputePipelineState
  }

  private static let initialization = Result<GPU, any Error> {
    guard let device = MTLCreateSystemDefaultDevice(),
      let url = Bundle.module.url(
        forResource: "CaptureSDRColor", withExtension: "metal", subdirectory: "Shaders")
    else { throw ImageCaptureFailure.encodingFailed }
    let library = try device.makeLibrary(
      source: String(contentsOf: url, encoding: .utf8), options: nil)
    guard let function = library.makeFunction(name: "capture_sdr_color") else {
      throw ImageCaptureFailure.encodingFailed
    }
    return GPU(device: device, pipeline: try device.makeComputePipelineState(function: function))
  }

  override class var outputFormat: CIFormat { .RGBAh }
  override class var outputIsOpaque: Bool { true }

  static func image(for pixel: CVPixelBuffer, color: CapturedImageColorInterpretation) throws
    -> CIImage
  {
    let gpu = try initialization.get()
    var createdCache: CVMetalTextureCache?
    guard CVMetalTextureCacheCreate(nil, nil, gpu.device, nil, &createdCache) == kCVReturnSuccess,
      let cache = createdCache
    else { throw ImageCaptureFailure.encodingFailed }
    let format = CVPixelBufferGetPixelFormatType(pixel)
    let ten =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    func texture(_ plane: Int, _ format: MTLPixelFormat) throws -> CVMetalTexture {
      var result: CVMetalTexture?
      guard
        CVMetalTextureCacheCreateTextureFromImage(
          nil, cache, pixel, nil, format, CVPixelBufferGetWidthOfPlane(pixel, plane),
          CVPixelBufferGetHeightOfPlane(pixel, plane), plane, &result) == kCVReturnSuccess,
        let result
      else { throw ImageCaptureFailure.unsupportedPixelFormat }
      return result
    }
    var coefficients = KirinoVideoYCbCrCoefficients()
    var gamut = KirinoVideoColorMatrix()
    guard
      kirino_video_ycbcr_coefficients(
        color.matrix, color.range, ten ? 10 : 8, &coefficients) == KIRINO_OK,
      kirino_video_linear_gamut(color.primaries, 1, &gamut) == KIRINO_OK
    else { throw ImageCaptureFailure.unsupportedColorMetadata }
    let luma = coefficients.rgb_to_ycbcr.row0
    let source = Source(
      buffer: pixel, y: try texture(0, ten ? .r16Unorm : .r8Unorm),
      uv: try texture(1, ten ? .rg16Unorm : .rg8Unorm),
      parameters: Parameters(
        coefficients: [luma.x, luma.z, luma.y, ten ? 65535 / 64 : 255],
        range: [
          coefficients.y_offset, coefficients.y_span,
          coefficients.chroma_center, coefficients.chroma_span,
        ],
        red: [gamut.row0.x, gamut.row0.y, gamut.row0.z, 0],
        green: [gamut.row1.x, gamut.row1.y, gamut.row1.z, 0],
        blue: [gamut.row2.x, gamut.row2.y, gamut.row2.z, 0],
        chromaPhase: chromaPhase(pixel), pq: color.transfer == 16 ? 1 : 0))
    let extent = CGRect(
      x: 0, y: 0, width: CVPixelBufferGetWidth(pixel), height: CVPixelBufferGetHeight(pixel))
    return try apply(withExtent: extent, inputs: nil, arguments: ["source": source])
  }

  private static func chromaPhase(_ pixel: CVPixelBuffer) -> SIMD2<Float> {
    let location =
      (CVBufferCopyAttachment(pixel, kCVImageBufferChromaLocationTopFieldKey, nil)
      ?? CVBufferCopyAttachment(pixel, kCVImageBufferChromaLocationBottomFieldKey, nil)) as? String
    let phases: [CFString: SIMD2<Float>] = [
      kCVImageBufferChromaLocation_Center: [0.5, 0.5],
      kCVImageBufferChromaLocation_TopLeft: [0, 0],
      kCVImageBufferChromaLocation_Top: [0.5, 0],
      kCVImageBufferChromaLocation_BottomLeft: [0, 1],
      kCVImageBufferChromaLocation_Bottom: [0.5, 1],
    ]
    return location.flatMap { phases[$0 as CFString] } ?? [0, 0.5]
  }

  override class func process(
    with inputs: [any CIImageProcessorInput]?, arguments: [String: Any]?,
    output: any CIImageProcessorOutput
  ) throws {
    guard let source = arguments?["source"] as? Source, let destination = output.metalTexture,
      let y = CVMetalTextureGetTexture(source.y), let uv = CVMetalTextureGetTexture(source.uv),
      let encoder = output.metalCommandBuffer?.makeComputeCommandEncoder()
    else { throw ImageCaptureFailure.encodingFailed }
    let pipeline = try initialization.get().pipeline
    var parameters = source.parameters
    var origin = SIMD2<Int32>(
      Int32(output.region.minX), Int32(CGFloat(y.height) - output.region.maxY))
    encoder.setComputePipelineState(pipeline)
    encoder.setTextures([y, uv, destination], range: 0..<3)
    encoder.setBytes(&parameters, length: MemoryLayout<Parameters>.stride, index: 0)
    encoder.setBytes(&origin, length: MemoryLayout<SIMD2<Int32>>.stride, index: 1)
    encoder.dispatchThreads(
      MTLSize(width: destination.width, height: destination.height, depth: 1),
      threadsPerThreadgroup: MTLSize(width: pipeline.threadExecutionWidth, height: 8, depth: 1))
    encoder.endEncoding()
  }
}
