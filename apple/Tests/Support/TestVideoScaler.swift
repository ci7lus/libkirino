// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

final class TestVideoScaler {
  let budget: OpaquePointer
  private(set) var handle: OpaquePointer?
  init(height: UInt32, frames: Int = 32, budget shared: OpaquePointer? = nil) throws {
    if let shared {
      budget = shared
      kirino_apple_video_scale_budget_retain(shared)
    } else {
      var raw: OpaquePointer?
      XCTAssertEqual(
        kirino_apple_video_scale_budget_create(
          frames, 96 * 1024 * 1024,
          128 * 1024 * 1024, &raw), KIRINO_OK)
      budget = try XCTUnwrap(raw)
    }
    var scaler: OpaquePointer?
    XCTAssertEqual(
      kirino_apple_video_scaler_create(height, 32 * 1024 * 1024, budget, &scaler), KIRINO_OK)
    handle = try XCTUnwrap(scaler)
  }
  deinit {
    destroy()
    kirino_apple_video_scale_budget_release(budget)
  }
  func destroy() {
    kirino_apple_video_scaler_destroy(handle)
    handle = nil
  }
  func reset() { kirino_apple_video_scaler_reset(handle) }
  var usage: KirinoAppleVideoScaleUsage {
    var value = KirinoAppleVideoScaleUsage()
    kirino_apple_video_scale_budget_usage(budget, &value)
    return value
  }
  func copy(
    _ sample: CMSampleBuffer, expected: KirinoStatus = KIRINO_OK,
    file: StaticString = #filePath, line: UInt = #line
  ) throws -> CMSampleBuffer? {
    var raw: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_video_scaler_copy(handle, sample, &raw, &bytes, nil)
    XCTAssertEqual(status, expected, file: file, line: line)
    let output = raw?.takeRetainedValue()
    if expected == KIRINO_OK {
      XCTAssertNotNil(output, file: file, line: line)
      XCTAssertGreaterThan(bytes, 0, file: file, line: line)
    } else {
      XCTAssertNil(output, file: file, line: line)
    }
    return output
  }
}
