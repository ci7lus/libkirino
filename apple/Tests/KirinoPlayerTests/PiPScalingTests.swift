// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PiPScalingTests: XCTestCase, @unchecked Sendable {
  private func scale(_ sample: CMSampleBuffer, height: Int32) async throws -> CMSampleBuffer {
    let compositor = try await YUVCaptionCompositor.make()
    let source = PlaybackSourceID(value: 7)
    let identity = PresentationIdentity(
      scope: .init(sourceID: source, generation: 1, epoch: 0),
      nativeEpoch: 0, sampleID: .init(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: .init(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
    let captions = AppliedCaptionSnapshot(
      scope: .init(generation: 1, revision: 1),
      sequence: 1, image: nil, position: nil)
    let target = CaptionTarget(pixelWidth: height == 12 ? 16 : 14, pixelHeight: height)
    return try await compositor.compose(
      sample: sample, identity: identity, captions: captions, target: target
    ).sample
  }

  func testBilinearYAndUVMatchReference() async throws {
    for depth in [8, 10] {
      for (height, full): (Int32, Bool) in [(12, false), (10, true)] {
        for (location, phaseX, phaseY) in [
          (kCVImageBufferChromaLocation_Left, 0.0, 0.5),
          (kCVImageBufferChromaLocation_Center, 0.5, 0.5),
          (kCVImageBufferChromaLocation_TopLeft, 0.0, 0.0),
          (kCVImageBufferChromaLocation_Top, 0.5, 0.0),
          (kCVImageBufferChromaLocation_BottomLeft, 0.0, 1.0),
          (kCVImageBufferChromaLocation_Bottom, 0.5, 1.0),
        ] {
          let source = try YUVReference.sample(depth: depth, full: full, matrix: 1)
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
          let output = try await scale(source, height: height)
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
  func testChromaPhaseAndTenBitPacking() async throws {
    for location in [
      kCVImageBufferChromaLocation_Left, kCVImageBufferChromaLocation_Center,
      kCVImageBufferChromaLocation_TopLeft, kCVImageBufferChromaLocation_Top,
      kCVImageBufferChromaLocation_BottomLeft, kCVImageBufferChromaLocation_Bottom,
    ] {
      let source = try YUVReference.sample(depth: 10, full: true, matrix: 6)
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
      CVBufferSetAttachment(
        pixel, kCVImageBufferChromaLocationTopFieldKey, location, .shouldPropagate)
      let result = try await scale(source, height: 12)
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
}
