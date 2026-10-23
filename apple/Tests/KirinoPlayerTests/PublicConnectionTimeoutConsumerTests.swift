// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer
import XCTest

final class PublicConnectionTimeoutConsumerTests: XCTestCase, @unchecked Sendable {
  func testCallerCanConfigureConnectionTimeout() async {
    let session = await PlaybackSession(connectionTimeout: .seconds(90))
    await session.stop()
  }
}
