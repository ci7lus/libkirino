// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

final class VideoScalerTests: XCTestCase {
  func testBilinearYAndUVMatchReference() throws {
    for depth in [8, 10] {
      for height: UInt32 in [12, 10] {
        for (location, phaseX, phaseY) in [
          (kCVImageBufferChromaLocation_Left, 0.0, 0.5),
          (kCVImageBufferChromaLocation_Center, 0.5, 0.5),
          (kCVImageBufferChromaLocation_TopLeft, 0.0, 0.0),
          (kCVImageBufferChromaLocation_Top, 0.5, 0.0),
          (kCVImageBufferChromaLocation_BottomLeft, 0.0, 1.0),
          (kCVImageBufferChromaLocation_Bottom, 0.5, 1.0),
        ] {
          let source = try YUVReference.sample(depth: depth, full: false, matrix: 1)
          let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
          CVBufferSetAttachment(
            pixel, kCVImageBufferChromaLocationTopFieldKey,
            location, .shouldPropagate)
          CVPixelBufferLockBaseAddress(pixel, [])
          for plane in 0..<2 {
            let width = CVPixelBufferGetWidthOfPlane(pixel, plane)
            let rows = CVPixelBufferGetHeightOfPlane(pixel, plane)
            let stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
            let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
            for y in 0..<rows {
              for x in 0..<(width * (plane == 0 ? 1 : 2)) {
                let code = 20 + x * 7 + y * 17
                if depth == 10 {
                  base.advanced(by: y * stride).assumingMemoryBound(to: UInt16.self)[x] =
                    UInt16(code * 4) << 6
                } else {
                  base.advanced(by: y * stride).assumingMemoryBound(to: UInt8.self)[x] = UInt8(code)
                }
              }
            }
          }
          CVPixelBufferUnlockBaseAddress(pixel, [])
          let scaler = try TestVideoScaler(height: height)
          let output = try XCTUnwrap(scaler.copy(source))
          let destination = try XCTUnwrap(CMSampleBufferGetImageBuffer(output))
          for plane in 0..<2 {
            let iw = CVPixelBufferGetWidthOfPlane(pixel, plane)
            let ih = CVPixelBufferGetHeightOfPlane(pixel, plane)
            let ow = CVPixelBufferGetWidthOfPlane(destination, plane)
            let oh = CVPixelBufferGetHeightOfPlane(destination, plane)
            let channels = plane == 0 ? 1 : 2
            let before = try YUVReference.codes(source, plane: plane, depth: depth)
            let after = try YUVReference.codes(output, plane: plane, depth: depth)
            for y in 0..<oh {
              for x in 0..<ow {
                for channel in 0..<channels {
                  let rawX =
                    plane == 0
                    ? (Double(x) + 0.5) * Double(iw) / Double(ow) - 0.5
                    : (((Double(x) * 2 + 1) * 8 / Double(ow * 2) - 0.5) - phaseX) / 2
                  let rawY =
                    plane == 0
                    ? (Double(y) + 0.5) * Double(ih) / Double(oh) - 0.5
                    : (((Double(y) * 2 + 1) * 6 / Double(oh * 2) - 0.5) - phaseY) / 2
                  let sx = max(0, min(Double(iw - 1), rawX))
                  let sy = max(0, min(Double(ih - 1), rawY))
                  let x0 = Int(sx)
                  let y0 = Int(sy)
                  let fx = sx - Double(x0)
                  let fy = sy - Double(y0)
                  func value(_ dx: Int, _ dy: Int) -> Double {
                    Double(
                      before[
                        (min(ih - 1, y0 + dy) * iw + min(iw - 1, x0 + dx)) * channels + channel])
                  }
                  let expected =
                    ((value(0, 0) * (1 - fx) + value(1, 0) * fx) * (1 - fy)
                    + (value(0, 1) * (1 - fx) + value(1, 1) * fx) * fy).rounded()
                  XCTAssertLessThanOrEqual(
                    abs(after[(y * ow + x) * channels + channel] - Int(expected)), 1)
                }
              }
            }
          }
          XCTAssertEqual(
            CMSampleBufferGetPresentationTimeStamp(output),
            CMSampleBufferGetPresentationTimeStamp(source))
          XCTAssertEqual(CMSampleBufferGetDuration(output), CMSampleBufferGetDuration(source))
        }
      }
    }
  }
  /// BS8K frames are at least as tall as any minimum height, so the scaler hands back the
  /// decoded HLG sample itself and allocates nothing: the 4K scale limit never applies.
  func testEightKHLGPassesThroughUntouched() throws {
    let sample = try HLGSamples.sample(width: 7680, height: 4320)
    for height: UInt32 in [0, 540, 2160] {
      let scaler = try TestVideoScaler(height: height)
      let output = try XCTUnwrap(scaler.copy(sample))
      XCTAssertTrue(output === sample, "height \(height)")
      XCTAssertEqual(scaler.liveImages, 0)
      XCTAssertEqual(scaler.usage.cache_bytes, 0)
    }
    HLGSamples.assertHLG(sample)
  }
  func testScaledHLGKeepsMetadataThroughResetAndCapacity() throws {
    let source = try HLGSamples.sample(width: 16, height: 8)
    let scaler = try TestVideoScaler(height: 12, frames: 1)
    try autoreleasepool {
      let held = try XCTUnwrap(scaler.copy(source))
      HLGSamples.assertHLG(held, "scaled")
      var origin = KirinoAppleVideoSourceMetadata()
      XCTAssertEqual(kirino_apple_video_source_metadata(held, &origin), KIRINO_OK)
      XCTAssertEqual([origin.video.width, origin.video.height], [16, 8])
      XCTAssertEqual(origin.video.transfer_characteristics, 18)
      XCTAssertEqual(origin.video.color_primaries, 9)
      XCTAssertEqual(origin.video.matrix_coefficients, 9)
      let codes = try YUVReference.codes(held, plane: 0, depth: 10)
      _ = try scaler.copy(source, expected: KIRINO_AGAIN)
      scaler.reset()
      XCTAssertEqual(try YUVReference.codes(held, plane: 0, depth: 10), codes, "held across reset")
      HLGSamples.assertHLG(held, "held across reset")
      XCTAssertEqual(scaler.liveImages, 1)
      _ = try scaler.copy(source, expected: KIRINO_AGAIN)
    }
    XCTAssertEqual(scaler.liveImages, 0, "releasing the held frame returns its capacity")
    let next = try XCTUnwrap(scaler.copy(source))
    HLGSamples.assertHLG(next, "after capacity returned")
    let codes = try YUVReference.codes(next, plane: 0, depth: 10)
    scaler.destroy()
    XCTAssertEqual(try YUVReference.codes(next, plane: 0, depth: 10), codes, "held across destroy")
    HLGSamples.assertHLG(next, "held across destroy")
  }
  func testNoopRetainsOriginalSample() throws {
    let sample = try videoScaleSample()
    for height: UInt32 in [0, 120, 180] {
      let scaler = try TestVideoScaler(height: height)
      let output = try XCTUnwrap(scaler.copy(sample))
      XCTAssertTrue(output === sample)
      XCTAssertEqual(scaler.liveImages, 0)
      XCTAssertEqual(scaler.usage.cache_bytes, 0)
    }
  }
  func testRetainedOutputSurvivesResetAndDestroy() throws {
    let scaler = try TestVideoScaler(height: 12)
    let output = try XCTUnwrap(scaler.copy(YUVReference.sample(depth: 8, full: false, matrix: 1)))
    let before = try YUVReference.codes(output, plane: 0, depth: 8)
    scaler.reset()
    scaler.destroy()
    XCTAssertEqual(try YUVReference.codes(output, plane: 0, depth: 8), before)
    XCTAssertEqual(scaler.liveImages, 1)
    XCTAssertEqual(scaler.usage.cache_bytes, 0)
  }
  func testSharedBudgetIncludesOldFormatAndWorker() throws {
    let first = try TestVideoScaler(height: 12, frames: 1)
    var retained: CMSampleBuffer? = try first.copy(
      YUVReference.sample(depth: 8, full: false, matrix: 1))
    first.destroy()
    let next = try TestVideoScaler(height: 14, budget: first.budget)
    let source = try YUVReference.sample(depth: 10, full: true, matrix: 6)
    _ = try next.copy(source, expected: KIRINO_AGAIN)
    XCTAssertNotNil(retained)
    retained = nil
    XCTAssertNotNil(try next.copy(source))
  }
  func testCapacityReturnsAgainThenResumes() throws {
    let scaler = try TestVideoScaler(height: 12, frames: 1)
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    var held: CMSampleBuffer? = try scaler.copy(sample)
    _ = try scaler.copy(sample, expected: KIRINO_AGAIN)
    XCTAssertNotNil(held)
    held = nil
    XCTAssertNotNil(try scaler.copy(sample))
  }
  func testRangeColorApertureAndOriginSurviveScale() throws {
    let sample = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    let scaler = try TestVideoScaler(height: 540)
    let output = try XCTUnwrap(scaler.copy(sample))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(output))
    XCTAssertEqual(CVPixelBufferGetWidth(pixel), 1080)
    XCTAssertEqual(
      CMVideoFormatDescriptionGetCleanAperture(
        try XCTUnwrap(CMSampleBufferGetFormatDescription(output)), originIsAtTopLeft: true),
      CGRect(x: 18, y: 4.5, width: 1020, height: 517.5))
    var origin = KirinoAppleVideoSourceMetadata()
    XCTAssertEqual(kirino_apple_video_source_metadata(output, &origin), KIRINO_OK)
    XCTAssertEqual(origin.video.width, 720)
    XCTAssertEqual(origin.video.sar_num, 4)
    XCTAssertEqual(origin.clean_aperture, CGRect(x: 12, y: 4, width: 680, height: 460))
    XCTAssertEqual(origin.video.matrix_coefficients, 1)
  }
  func testChromaPhaseAndTenBitPacking() throws {
    for location in [
      kCVImageBufferChromaLocation_Left, kCVImageBufferChromaLocation_Center,
      kCVImageBufferChromaLocation_TopLeft, kCVImageBufferChromaLocation_Top,
      kCVImageBufferChromaLocation_BottomLeft, kCVImageBufferChromaLocation_Bottom,
    ] {
      let source = try YUVReference.sample(depth: 10, full: true, matrix: 6)
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
      CVBufferSetAttachment(
        pixel, kCVImageBufferChromaLocationTopFieldKey, location, .shouldPropagate)
      let scaler = try TestVideoScaler(height: 12)
      let result = try XCTUnwrap(scaler.copy(source))
      let output = try XCTUnwrap(CMSampleBufferGetImageBuffer(result))
      XCTAssertEqual(
        CVPixelBufferGetPixelFormatType(output), kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)
      CVPixelBufferLockBaseAddress(output, .readOnly)
      for plane in 0..<2 {
        let words = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(output, plane))
          .assumingMemoryBound(to: UInt16.self)
        let row = CVPixelBufferGetBytesPerRowOfPlane(output, plane) / 2
        for y in 0..<CVPixelBufferGetHeightOfPlane(output, plane) {
          for x in 0..<(CVPixelBufferGetWidthOfPlane(output, plane) * (plane == 0 ? 1 : 2)) {
            XCTAssertEqual(words[y * row + x] & 63, 0)
          }
        }
      }
      CVPixelBufferUnlockBaseAddress(output, .readOnly)
    }
  }
  func testTextureFailureReturnsItsLiveReservation() throws {
    var pixel: CVPixelBuffer?
    XCTAssertEqual(
      CVPixelBufferCreate(
        nil, 8, 6, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        nil, &pixel), kCVReturnSuccess)
    let buffer = try XCTUnwrap(pixel)
    XCTAssertNil(CVPixelBufferGetIOSurface(buffer))
    CVBufferSetAttachment(
      buffer, kCVImageBufferChromaLocationTopFieldKey,
      kCVImageBufferChromaLocation_Left, .shouldPropagate)
    var description: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: buffer,
        formatDescriptionOut: &description), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: .zero, decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: buffer,
        formatDescription: try XCTUnwrap(description), sampleTiming: &timing,
        sampleBufferOut: &sample), noErr)
    let scaler = try TestVideoScaler(height: 12)
    _ = try scaler.copy(try XCTUnwrap(sample), expected: KIRINO_UNSUPPORTED)
    XCTAssertEqual(scaler.liveImages, 0)
    XCTAssertEqual(scaler.usage.image_bytes, 0)
  }
  func testMissingColorMetadataDoesNotPreventYUVScale() throws {
    let source = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
    for key in [
      kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
      kCVImageBufferTransferFunctionKey,
    ] {
      CVBufferRemoveAttachment(pixel, key)
    }
    let scaler = try TestVideoScaler(height: 12)
    let output = try XCTUnwrap(scaler.copy(source))
    var origin = KirinoAppleVideoSourceMetadata()
    XCTAssertEqual(kirino_apple_video_source_metadata(output, &origin), KIRINO_OK)
    XCTAssertEqual(origin.video.matrix_coefficients, 0)
    XCTAssertEqual(origin.video.color_evidence, KIRINO_EVIDENCE_UNKNOWN)
  }
  func testUnsupportedMetadataReportsConversionFailure() throws {
    let sample = try videoScaleSample(width: 8, height: 6)
    CVBufferRemoveAttachment(
      try XCTUnwrap(CMSampleBufferGetImageBuffer(sample)), kCVImageBufferChromaLocationTopFieldKey)
    let scaler = try TestVideoScaler(height: 12)
    var output: Unmanaged<CMSampleBuffer>?
    var bytes = 99
    var failure = KirinoAppleFailureDetail()
    XCTAssertEqual(
      kirino_apple_video_scaler_copy(scaler.handle, sample, &output, &bytes, &failure),
      KIRINO_UNSUPPORTED)
    XCTAssertNil(output)
    XCTAssertEqual(bytes, 0)
    XCTAssertEqual(failure.operation, KIRINO_APPLE_FAILURE_FRAME_CONVERSION)
    XCTAssertEqual(failure.primary_status, KIRINO_UNSUPPORTED)
    XCTAssertEqual(scaler.liveImages, 0)
  }
  func testNoopReleasesOldPoolWhileRetainedImageRemainsCharged() throws {
    let scaler = try TestVideoScaler(height: 12)
    let retained = try XCTUnwrap(scaler.copy(YUVReference.sample(depth: 8, full: false, matrix: 1)))
    let sample = try videoScaleSample(width: 64, height: 48)
    XCTAssertTrue(try XCTUnwrap(scaler.copy(sample)) === sample)
    XCTAssertEqual(scaler.usage.cache_bytes, 0)
    XCTAssertEqual(scaler.liveImages, 1)
    XCTAssertEqual(try YUVReference.codes(retained, plane: 0, depth: 8).first, 100)
  }
}
