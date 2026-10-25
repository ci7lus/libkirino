// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class HTTPRecordingRecoveryTests: XCTestCase, @unchecked Sendable {
  func testFullRingDisconnectContinuesFromAcceptedBytes() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 128 * 1024, initialBytes: 32768)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 8192)
    defer { input.cancel() }
    _ = try await input.open()
    let deadline = ContinuousClock.now + .seconds(2)
    while input.peakBufferBytes < 8192 && ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertEqual(input.peakBufferBytes, 8192)
    server.disconnect()
    server.releaseDelayedBodies()
    XCTAssertEqual(server.requests.count, 1)
    let (bytes, failure) = await InputTestDriver.drain(input)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("if-range: \"fixture-v1\"") == true)
  }
}
