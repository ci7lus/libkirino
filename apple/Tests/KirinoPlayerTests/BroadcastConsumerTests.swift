// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class BroadcastConsumerTests: XCTestCase, @unchecked Sendable {
  private func input() throws -> Data {
    let fixture = try BroadcastFixture()
    try fixture.load(Array("Content-Type: text/plain\r\n\r\none".utf8))
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    return try fixture.addingResources(
      to: Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts")))
  }
  private func current(_ session: PlaybackSession) async throws -> BroadcastSnapshot {
    let end = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < end {
      if let value = try? await session.broadcastSnapshot(),
        value.modules.contains(where: { $0.state == .available })
      {
        return value
      }
      try await Task.sleep(for: .milliseconds(5))
    }
    throw BroadcastAccessError.deadline
  }
  private func reject(_ key: BroadcastModuleKey, in session: PlaybackSession) async throws {
    do {
      _ = try await session.module(key, timeout: .milliseconds(50))
      XCTFail("old scope acquired a current module")
    } catch BroadcastAccessError.stale {} catch BroadcastAccessError.disabled {}
  }
  @OutputActor func testSeekAndExplicitServicePrepareInvalidateOldScope() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-broadcast-consumer-\(UUID().uuidString).ts")
    try input().write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    let first = try await current(session)
    let key = try XCTUnwrap(first.modules.first?.key)
    let service = try XCTUnwrap(first.catalog?.services.first?.serviceID)
    let owned = try await session.module(key)
    _ = try await session.seek(toElapsed: PlaybackTime(value: 0, timescale: 1), mode: .exact)
    try await reject(key, in: session)
    _ = try await session.prepare(
      PlaybackSourceContext(.file(url)), service: .ts(serviceID: service))
    let next = try await current(session)
    XCTAssertNotEqual(next.modules.first?.key.observation, key.observation)
    try await reject(key, in: session)
    await session.stop()
    XCTAssertEqual(try owned.resources.first?.copyBody(), Data("one".utf8))
  }
  @OutputActor func testLivePauseAndFreshPlayReacquireResources() async throws {
    let server = try HTTPFixtureServer(.persistent, body: input())
    defer { server.stop() }
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    let first = try await current(session)
    let old = try XCTUnwrap(first.modules.first?.key)
    let owned = try await session.module(old)
    await session.pause()
    inputAssertEqual(await session.activeWorkers, 0)
    try await reject(old, in: session)
    try await session.play()
    let next = try await current(session)
    let fresh = try XCTUnwrap(next.modules.first?.key)
    XCTAssertNotEqual(fresh.observation, old.observation)
    let reopened = try await session.module(fresh)
    XCTAssertEqual(try reopened.resources.first?.copyBody(), Data("one".utf8))
    try await reject(old, in: session)
    await session.stop()
    XCTAssertEqual(try owned.resources.first?.copyBody(), Data("one".utf8))
    XCTAssertEqual(server.requests.count, 2)
  }
}
