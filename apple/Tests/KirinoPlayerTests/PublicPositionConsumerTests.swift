// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer
import XCTest

final class PublicPositionConsumerTests: XCTestCase, @unchecked Sendable {
  func testPublicSnapshotAndSubscription() async throws {
    let session = await PlaybackSession()
    let value: PlaybackPositionSnapshot = await session.position()
    XCTAssertEqual(value.state, .idle)
    XCTAssertEqual(value.seekCapabilities.approximateElapsed, .unavailable(.notPrepared))
    let mode: RecordingSeekMode = .approximate
    XCTAssertNotEqual(mode, .exact)
    let updates: InformationObservation = try await session.observeInformation([.progress])
    var iterator = updates.makeAsyncIterator()
    let first = try await iterator.next()
    guard case .progress(let position) = first?.values.first else {
      return XCTFail("missing progress")
    }
    XCTAssertEqual(position, value)
    await updates.cancel()
    await session.stop()
  }
}
