// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer
import XCTest

final class PublicPositionConsumerTests: XCTestCase, @unchecked Sendable {
  func testPublicSnapshotAndSubscription() async throws {
    let session = await PlaybackSession()
    let value: PlaybackPositionSnapshot = await session.position()
    XCTAssertEqual(value.state, .idle)
    let updates: AsyncStream<PlaybackPositionSnapshot> = try await session.positionUpdates()
    var iterator = updates.makeAsyncIterator()
    let first = await iterator.next()
    XCTAssertEqual(first, value)
    await session.stop()
  }
}
