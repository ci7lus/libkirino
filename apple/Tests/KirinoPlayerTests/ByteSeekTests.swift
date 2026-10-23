import Foundation
// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class ByteSeekTests: XCTestCase {
  func testFractionBoundsAndRounding() throws {
    XCTAssertEqual(try byteSeekOffset(fraction: 0, length: 1), 0)
    XCTAssertEqual(try byteSeekOffset(fraction: 1.nextDown, length: 1), 0)
    XCTAssertEqual(try byteSeekOffset(fraction: 0.5667777, length: 1_000_000), 566777)
    XCTAssertLessThan(
      try byteSeekOffset(fraction: 1.nextDown, length: UInt64(Int64.max)), UInt64(Int64.max))
    for f in [Double.nan, .infinity, -.infinity, -0.1, 1.1] {
      XCTAssertThrowsError(try byteSeekOffset(fraction: f, length: 100))
    }
    XCTAssertThrowsError(try byteSeekOffset(fraction: 0, length: 0))
  }
  func testWrappedMediaKeepsElapsedAndTimeSeekInSourceCoordinates() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(.file(root.appendingPathComponent(".local/acceptance/wrap.ts")))
    let result = try await session.seek(toElapsed: PlaybackTime(value: 1, timescale: 1))
    let elapsed = try XCTUnwrap(result.actual.elapsed)
    XCTAssertGreaterThanOrEqual(elapsed.cmTime.seconds, 0.5)
    XCTAssertLessThan(elapsed.cmTime.seconds, 2)
    await session.stop()
  }

  func testVBRFractionSeekUsesRangeAndActualSample() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/byte-seek-vbr.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(.http(HTTPRequest(url: server.url, kind: .recording)))
    let result = try await session.seek(toByteFraction: 0.5667777)
    XCTAssertEqual(result.requestedOffset, UInt64((0.5667777 * Double(data.count)).rounded(.down)))
    XCTAssertGreaterThanOrEqual(
      try XCTUnwrap(result.actual.bytePosition?.offset), result.requestedOffset)
    XCTAssertEqual(result.actual.state, .paused)
    XCTAssertTrue(server.requests.contains { $0.lowercased().contains("range: bytes=") })
    let before = await session.position()
    do {
      _ = try await session.seek(toByteFraction: .nan)
      XCTFail("NaN accepted")
    } catch {}
    let after = await session.position()
    XCTAssertEqual(before.epoch, after.epoch)
    let end = try await session.seek(toByteFraction: 1)
    XCTAssertEqual(end.actual.state, .ended)
    XCTAssertEqual(end.actual.bytePosition?.offset, UInt64(data.count))
    XCTAssertEqual(end.actual.bytePosition?.basis, .endOfInput)
    await session.stop()
  }

}
