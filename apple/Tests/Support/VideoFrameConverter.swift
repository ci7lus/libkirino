// SPDX-License-Identifier: MPL-2.0
import CoreVideo
import KirinoAppleBridge
import XCTest

final class VideoFrameConverter {
  private(set) var pointer: OpaquePointer?

  init(budget: OpaquePointer? = nil) throws {
    var converter: OpaquePointer?
    XCTAssertEqual(kirino_apple_video_converter_create(budget, &converter), KIRINO_OK)
    pointer = try XCTUnwrap(converter)
  }

  deinit { kirino_apple_video_converter_destroy(pointer) }

  func reset() { kirino_apple_video_converter_reset(pointer) }

  func destroy() {
    kirino_apple_video_converter_destroy(pointer)
    pointer = nil
  }

  func copy(_ frame: OpaquePointer) throws -> CVPixelBuffer {
    var pixel: Unmanaged<CVPixelBuffer>?
    XCTAssertEqual(
      kirino_apple_video_converter_copy_pixel_buffer(pointer, frame, &pixel, nil), KIRINO_OK)
    return try XCTUnwrap(pixel?.takeRetainedValue())
  }
}
