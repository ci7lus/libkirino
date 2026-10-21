// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo

enum ImageSamples {
  static func video(
    width: Int = 64, height: Int = 48, luma: UInt8 = 100,
    pixelFormat: OSType = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
  ) throws -> CMSampleBuffer {
    var buffer: CVPixelBuffer?
    let status = CVPixelBufferCreate(
      nil, width, height,
      pixelFormat,
      [
        kCVPixelBufferIOSurfacePropertiesKey: [:],
        kCVPixelBufferMetalCompatibilityKey: true,
      ] as CFDictionary, &buffer)
    guard status == noErr, let buffer else { throw SyntheticSampleError.status(status) }
    CVPixelBufferLockBaseAddress(buffer, [])
    for plane in 0..<2 {
      if let base = CVPixelBufferGetBaseAddressOfPlane(buffer, plane) {
        memset(
          base, plane == 0 ? Int32(luma) : 128,
          CVPixelBufferGetBytesPerRowOfPlane(buffer, plane)
            * CVPixelBufferGetHeightOfPlane(buffer, plane))
      }
    }
    CVPixelBufferUnlockBaseAddress(buffer, [])
    CVBufferSetAttachment(
      buffer, kCVImageBufferYCbCrMatrixKey,
      kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
    CVBufferSetAttachment(
      buffer, kCVImageBufferColorPrimariesKey,
      kCVImageBufferColorPrimaries_ITU_R_709_2, .shouldPropagate)
    CVBufferSetAttachment(
      buffer, kCVImageBufferTransferFunctionKey,
      kCVImageBufferTransferFunction_ITU_R_709_2, .shouldPropagate)
    var description: CMVideoFormatDescription?
    var result = CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: nil,
      imageBuffer: buffer, formatDescriptionOut: &description)
    guard result == noErr, let description else { throw SyntheticSampleError.status(result) }
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: .zero, decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    result = CMSampleBufferCreateReadyWithImageBuffer(
      allocator: nil, imageBuffer: buffer,
      formatDescription: description, sampleTiming: &timing, sampleBufferOut: &sample)
    guard result == noErr, let sample else { throw SyntheticSampleError.status(result) }
    return sample
  }
}
