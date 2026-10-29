// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

final class VideoScaleLayoutTests: XCTestCase {
  func testMinimumHeightUsesAspectAndEvenRounding() throws {
    for (w, h, minimum, expectedW, expectedH) in [
      (320, 180, 540, 960, 540), (320, 240, 540, 720, 540),
      (320, 180, 541, 964, 542), (3, 2, 6, 10, 6),
    ] {
      let sample = try videoScaleSample(width: w, height: h)
      var result = KirinoAppleVideoScaleLayout()
      XCTAssertEqual(kirino_apple_video_scale_layout(sample, UInt32(minimum), &result), KIRINO_OK)
      XCTAssertTrue(result.required)
      XCTAssertEqual(result.width, Int32(expectedW))
      XCTAssertEqual(result.height, Int32(expectedH))
    }
  }
  func testSARAndApertureRemainDistinct() throws {
    let sample = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    var result = KirinoAppleVideoScaleLayout()
    XCTAssertEqual(kirino_apple_video_scale_layout(sample, 540, &result), KIRINO_OK)
    XCTAssertEqual(result.width, 1080)
    XCTAssertEqual(result.height, 540)
    XCTAssertEqual(result.clean_aperture, CGRect(x: 18, y: 4.5, width: 1020, height: 517.5))
  }
  func testDisabledAndSufficientHeightSkipNewValidation() throws {
    let sample = try videoScaleSample(width: 320, height: 240, sar: (0, 1))
    for minimum: UInt32 in [0, 240, 120] {
      var result = KirinoAppleVideoScaleLayout()
      XCTAssertEqual(kirino_apple_video_scale_layout(sample, minimum, &result), KIRINO_OK)
      XCTAssertFalse(result.required)
      XCTAssertEqual(result.width, 320)
      XCTAssertEqual(result.height, 240)
    }
  }
  func testLayoutRejectsOverflowAndLimits() throws {
    for sar in [(0, 1), (-1, 1), (1, 0), (Int.max, 1)] {
      let sample = try videoScaleSample(sar: sar)
      var result = KirinoAppleVideoScaleLayout()
      XCTAssertEqual(kirino_apple_video_scale_layout(sample, 540, &result), KIRINO_UNSUPPORTED)
    }
    var result = KirinoAppleVideoScaleLayout()
    let wide = try videoScaleSample(width: 4096, height: 2)
    XCTAssertEqual(kirino_apple_video_scale_layout(wide, 2160, &result), KIRINO_LIMIT)
    let sample = try videoScaleSample()
    XCTAssertEqual(kirino_apple_video_scale_layout(sample, 2161, &result), KIRINO_INVALID_DATA)
    XCTAssertEqual(kirino_apple_video_scale_layout(nil, 540, &result), KIRINO_INVALID_DATA)
    let malformed = try videoScaleSample(aperture: CGRect(x: -1, y: 0, width: 320, height: 180))
    XCTAssertEqual(kirino_apple_video_scale_layout(malformed, 540, &result), KIRINO_UNSUPPORTED)
  }
  func testAbsentSARUsesSquarePixelsWithoutInventingProvenance() throws {
    let sample = try videoScaleSample(sar: nil)
    var result = KirinoAppleVideoScaleLayout()
    XCTAssertEqual(kirino_apple_video_scale_layout(sample, 540, &result), KIRINO_OK)
    XCTAssertEqual(result.width, 960)
    var origin = KirinoAppleVideoSourceMetadata()
    XCTAssertEqual(kirino_apple_video_source_metadata(sample, &origin), KIRINO_AGAIN)
  }
}
