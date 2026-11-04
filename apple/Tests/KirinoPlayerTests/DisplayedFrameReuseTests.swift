// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import XCTest

@testable import KirinoPlayer

final class DisplayedFrameReuseTests: XCTestCase {
  // Both owners stay alive, so their identifiers cannot be reused.
  private let owner = NSObject(), other = NSObject()
  private var renderer: ObjectIdentifier { ObjectIdentifier(owner) }

  private func pixel() throws -> CVPixelBuffer {
    let sample = try SyntheticSamples.video(at: .zero)
    return try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
  }

  func testReusesAnObservationOnlyWithinTheLimit() throws {
    var reuse = DisplayedFrameReuse()
    let buffer = try pixel()
    let stamp = VideoObservationStamp(revision: 4, uptimeNanoseconds: 1_000_000)
    reuse.record(renderer, buffer: buffer, stamp: stamp)
    let hit = try XCTUnwrap(
      reuse.reusable(for: renderer, within: .milliseconds(16), now: 17_000_000))
    XCTAssertTrue(hit.buffer === buffer)
    XCTAssertEqual(hit.stamp, stamp, "a reused frame keeps the stamp of its observation")
    XCTAssertNil(reuse.reusable(for: renderer, within: .milliseconds(16), now: 17_000_001))
    XCTAssertNil(reuse.reusable(for: renderer, within: .zero, now: 1_000_000))
  }

  func testOtherRendererOrInvalidationNeedsAFreshObservation() throws {
    var reuse = DisplayedFrameReuse()
    reuse.record(renderer, buffer: try pixel(), stamp: .init(revision: 1, uptimeNanoseconds: 10))
    XCTAssertNil(
      reuse.reusable(for: ObjectIdentifier(other), within: .milliseconds(16), now: 10))
    reuse.invalidate()
    XCTAssertNil(reuse.reusable(for: renderer, within: .milliseconds(16), now: 10))
  }

  func testAnEmptyObservationIsReusedAsEmpty() throws {
    var reuse = DisplayedFrameReuse()
    reuse.record(renderer, buffer: nil, stamp: .init(revision: 2, uptimeNanoseconds: 10))
    let hit = try XCTUnwrap(reuse.reusable(for: renderer, within: .milliseconds(16), now: 20))
    XCTAssertNil(hit.buffer)
  }
}
