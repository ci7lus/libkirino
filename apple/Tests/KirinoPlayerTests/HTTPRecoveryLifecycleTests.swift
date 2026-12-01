// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class HTTPRecoveryLifecycleTests: XCTestCase, @unchecked Sendable {
  func testPreparedOpenWaitsUntilPlaybackExplicitlyEnabled() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let source = try PreparedSource(
      PlaybackSourceContext(
        .http(
          .init(
            url: server.url, kind: .recording))), readStallRecoveryDelay: .milliseconds(50))
    let opened = try await source.open(purpose: .prepare)
    let http = try XCTUnwrap(source.primaryHTTPInput(for: opened))
    defer { http.cancel() }
    let initial = try await readExactly(opened.driver, count: 4096)
    XCTAssertEqual(initial.count, 4096)
    let waiting = Task.detached { opened.driver.read(4096, whileWaiting: {}) }
    try await waitUntil { http.waitingReaders > 0 }
    try await Task.sleep(for: .milliseconds(150))
    XCTAssertEqual(server.requests.count, 1, "preparation must retain its full read budget")
    opened.driver.interrupt()
    let preparationResult = await waiting.value
    XCTAssertEqual(preparationResult, .control)
    source.enablePlaybackReadRecovery(for: opened)
    let recovered = Task.detached { opened.driver.read(4096, whileWaiting: {}) }
    try await waitUntil { server.requests.count == 2 }
    server.releaseDelayedBodies()
    guard case .bytes = await recovered.value else { return XCTFail("playback did not recover") }
    http.cancel()
    await opened.driver.join()
  }

  func testCachedSeekDisablesOldPolicyAndRejectsStaleEnable() async throws {
    let bytes = dvrTransport()
    let prefixCount = bytes.count / 2 / 188 * 188
    let server = try HTTPFixtureServer(.rangeDelayed, body: bytes, initialBytes: prefixCount)
    defer { server.stop() }
    let source = try PreparedSource(
      PlaybackSourceContext(
        .http(
          .init(
            url: server.url, kind: .recording))),
      buffering: .init(
        buffers: .init(
          pastBufferBytes: bytes.count * 2, futureBufferBytes: 188 * 32)),
      readStallRecoveryDelay: .milliseconds(50))
    let first = try await source.open(purpose: .prepare)
    let http = try XCTUnwrap(source.primaryHTTPInput(for: first))
    defer { http.cancel() }
    _ = try await readExactly(first.driver, count: prefixCount)
    // Confirm the known synthetic transport through the real admission API;
    // no fake origin or native decoder is involved.
    let analysis = try source.mediaAnalysis(for: first, transport: .ts)
    withExtendedLifetime(analysis) {}
    source.enablePlaybackReadRecovery(for: first)
    first.driver.cancel()
    XCTAssertEqual(http.rawRead(1), .control)  // consume retired-reader interrupt before new wait
    let replay = try await source.open(
      purpose: .recordingSeek,
      seek: .mediaTime(.init(value: 3, timescale: 1)))
    XCTAssertEqual(replay.connection, first.connection)
    XCTAssertNotEqual(replay.id, first.id)
    XCTAssertTrue(source.primaryHTTPInput(for: replay) === http, "must be actual cache reuse")
    XCTAssertNotNil(replay.dvrClock)
    source.enablePlaybackReadRecovery(for: first)  // obsolete id must not re-enable shared HTTP
    let preparing = Task.detached { () -> InputRead in
      while true {
        let result = replay.driver.read(4096, whileWaiting: {})
        if case .bytes = result { continue }
        return result
      }
    }
    try await waitUntil { http.waitingReaders > 0 }
    try await Task.sleep(for: .milliseconds(150))
    XCTAssertEqual(server.requests.count, 1, "cache seek preparation must disable old gate")
    replay.driver.interrupt()
    let preparationResult = await preparing.value
    XCTAssertEqual(preparationResult, .control)
    source.enablePlaybackReadRecovery(for: replay)
    let playing = Task.detached { replay.driver.read(4096, whileWaiting: {}) }
    try await waitUntil { server.requests.count == 2 }
    server.releaseDelayedBodies()
    guard case .bytes = await playing.value else {
      return XCTFail("current cache reader did not recover")
    }
    replay.driver.cancel()
    await source.shutdown()
  }

  private func readExactly(_ driver: any InputDriver, count: Int) async throws -> Data {
    try await Task.detached {
      var bytes = Data()
      while bytes.count < count {
        guard case .bytes(let next, _) = driver.read(count - bytes.count) else {
          throw InputFailure.ioError
        }
        bytes.append(next)
      }
      return bytes
    }.value
  }
  private func waitUntil(_ condition: () -> Bool) async throws {
    let end = ContinuousClock.now + .seconds(3)
    while !condition() {
      guard ContinuousClock.now < end else { throw InputFailure.ioError }
      try await Task.sleep(for: .milliseconds(2))
    }
  }
}
