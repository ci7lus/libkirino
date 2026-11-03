// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class HDRVideoTests: XCTestCase, @unchecked Sendable {
  func testScalerReturnsCapacityAfterGPUCompletion() throws {
    let scaler = try TestVideoScaler(height: 12)
    try autoreleasepool {
      let source = try YUVReference.sample(depth: 10, full: false, matrix: 9)
      let output = try XCTUnwrap(scaler.copy(source))
      CVBufferRemoveAllAttachments(try XCTUnwrap(CMSampleBufferGetImageBuffer(output)))
    }
    XCTAssertEqual(scaler.liveImages, 0)
    scaler.reset()
    scaler.destroy()
    XCTAssertEqual(scaler.usage.images, 0)
  }
  func testConverterReturnsCapacityWithItsPoolAlive() async throws {
    let frame = try await FrameBridgeTests.frame("mpeg2-mono", kind: KIRINO_MEDIA_VIDEO)
    var raw: OpaquePointer?
    var limits = KirinoVideoLimits(
      max_image_bytes: 32 * 1024 * 1024,
      max_bytes: 224 * 1024 * 1024, max_images: 3 + 2)
    XCTAssertEqual(kirino_video_budget_create(&limits, &raw), KIRINO_OK)
    let budget = try XCTUnwrap(raw)
    defer { kirino_video_budget_release(budget) }
    let converter = try VideoFrameConverter(budget: budget)
    for _ in 0..<8 {
      try autoreleasepool {
        let pixel = try converter.copy(frame.pointer)
        XCTAssertEqual(CVPixelBufferGetWidth(pixel), 320)
        CVBufferRemoveAllAttachments(pixel)
      }
      var usage = KirinoVideoUsage()
      kirino_video_budget_usage(budget, &usage)
      XCTAssertEqual(usage.images, usage.cache_images)
      XCTAssertEqual(usage.cache_images, 3)
      XCTAssertEqual(usage.image_bytes, 0)
      XCTAssertEqual(usage.workspace_bytes, 64 * 1024 + 512 * (320 + 240 + 16))
    }
    converter.destroy()
    var usage = KirinoVideoUsage()
    kirino_video_budget_usage(budget, &usage)
    XCTAssertEqual(usage.cache_bytes, 0)
    XCTAssertEqual(usage.workspace_bytes, 0)
  }
}
