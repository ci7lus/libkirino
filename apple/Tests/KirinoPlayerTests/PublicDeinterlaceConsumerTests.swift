// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer
import XCTest

final class PublicDeinterlaceConsumerTests: XCTestCase, @unchecked Sendable {
  func testCallerChoosesTheDeinterlaceModeForASession() async {
    XCTAssertEqual(DeinterlaceMode(), DeinterlaceMode(.yadif, output: .perField))
    let session = await PlaybackSession(
      connectionTimeout: .seconds(30), deinterlace: DeinterlaceMode(output: .perFrame))
    await session.stop()
  }
}
