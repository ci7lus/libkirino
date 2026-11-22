// SPDX-License-Identifier: MPL-2.0
import CoreImage
import CoreVideo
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
    let matrix: SIMD2<Float>
    switch color.matrix {
    case 5, 6: matrix = [0.299, 0.114]
    case 9: matrix = [0.2627, 0.0593]
    default: matrix = [0.2126, 0.0722]
    }
    // H.273 primaries and D65, expressed in linear BT.709.
    let rows: [SIMD4<Float>]
    switch color.primaries {
    case 5:
      rows = [[1.0440432, -0.0440432, 0, 0], [0, 1, 0, 0], [0, 0.0117934, 0.9882066, 0]]
    case 6:
      rows = [
        [0.9395421, 0.0501814, 0.0102766, 0],
        [0.0177722, 0.9657929, 0.0164349, 0],
        [-0.0016216, -0.0043697, 1.0059913, 0],
      ]
    case 9:
      rows = [
        [1.6604910, -0.5876411, -0.0728499, 0],
        [-0.1245505, 1.1328999, -0.0083494, 0],
        [-0.0181508, -0.1005789, 1.1187297, 0],
      ]
    default:
      rows = [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0]]
    }
    let multiplier: Float = ten ? 4 : 1
    let maxCode: Float = ten ? 1023 : 255
    let full = color.range == 2
    let source = Source(
      buffer: pixel, y: try texture(0, ten ? .r16Unorm : .r8Unorm),
      uv: try texture(1, ten ? .rg16Unorm : .rg8Unorm),
      parameters: Parameters(
        coefficients: [matrix.x, matrix.y, 1 - matrix.x - matrix.y, ten ? 65535 / 64 : 255],
        range: [
          full ? 0 : 16 * multiplier, full ? maxCode : 219 * multiplier,
          128 * multiplier, full ? maxCode : 224 * multiplier,
        ],
        red: rows[0], green: rows[1], blue: rows[2],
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
