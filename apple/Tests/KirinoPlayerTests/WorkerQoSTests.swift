// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class WorkerQoSTests: XCTestCase {
  func testOnlyMPEG2VideoRunsAtUtility() {
    XCTAssertTrue(MediaWorker.efficientDecoding(videoCodecs: [.mpeg2]))
    XCTAssertTrue(MediaWorker.efficientDecoding(videoCodecs: [.mpeg2, .mpeg2]))
    XCTAssertFalse(MediaWorker.efficientDecoding(videoCodecs: [.mpeg2, .h264]))
    XCTAssertFalse(MediaWorker.efficientDecoding(videoCodecs: [.hevc]))
    XCTAssertFalse(
      MediaWorker.efficientDecoding(videoCodecs: []),
      "audio-only input keeps the caller's QoS")
  }
}
