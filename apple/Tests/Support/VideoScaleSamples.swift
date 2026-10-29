// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

func videoScaleSample(
  width: Int = 320, height: Int = 180,
  sar: (Int, Int)? = (1, 1), aperture: CGRect? = nil,
  format: OSType = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
) throws -> CMSampleBuffer {
  let original = try ImageSamples.video(width: width, height: height, pixelFormat: format)
  let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(original))
  if let sar {
    CVBufferSetAttachment(
      pixel, kCVImageBufferPixelAspectRatioKey,
      [
        kCVImageBufferPixelAspectRatioHorizontalSpacingKey: sar.0,
        kCVImageBufferPixelAspectRatioVerticalSpacingKey: sar.1,
      ] as CFDictionary, .shouldPropagate)
  }
  CVBufferSetAttachment(
    pixel, kCVImageBufferChromaLocationTopFieldKey,
    kCVImageBufferChromaLocation_Left, .shouldPropagate)
  if let aperture {
    CVBufferSetAttachment(
      pixel, kCVImageBufferCleanApertureKey,
      [
        kCVImageBufferCleanApertureWidthKey: aperture.width,
        kCVImageBufferCleanApertureHeightKey: aperture.height,
        kCVImageBufferCleanApertureHorizontalOffsetKey: aperture.midX - CGFloat(width) / 2,
        kCVImageBufferCleanApertureVerticalOffsetKey: aperture.midY - CGFloat(height) / 2,
      ] as CFDictionary,
      .shouldPropagate)
  }
  var description: CMVideoFormatDescription?
  XCTAssertEqual(
    CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: nil, imageBuffer: pixel,
      formatDescriptionOut: &description), noErr)
  var timing = CMSampleTimingInfo(
    duration: CMTime(value: 1, timescale: 30),
    presentationTimeStamp: CMTime(value: 7, timescale: 1), decodeTimeStamp: .invalid)
  var sample: CMSampleBuffer?
  XCTAssertEqual(
    CMSampleBufferCreateReadyWithImageBuffer(
      allocator: nil, imageBuffer: pixel,
      formatDescription: try XCTUnwrap(description), sampleTiming: &timing, sampleBufferOut: &sample
    ), noErr)
  return try XCTUnwrap(sample)
}
