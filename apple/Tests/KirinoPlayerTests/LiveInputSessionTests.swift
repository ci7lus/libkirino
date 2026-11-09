// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class LiveInputSessionTests: XCTestCase, @unchecked Sendable {
  func testConcurrentFirstSubscribersOpenOnce() async throws {
    let server = try HTTPFixtureServer(.persistentDelayed, size: 32768, initialBytes: 4096)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 4 * 1024 * 1024))
    async let playback = input.attach(.livePlayback)
    async let capture = input.attach(.captureFeed)
    let (first, second) = try await (playback, capture)
    XCTAssertEqual(server.requests.count, 1)
    server.releaseDelayedBodies()
    let a = await InputTestDriver.read(first.driver)
    let b = await InputTestDriver.read(second.driver)
    XCTAssertEqual(a, b)
    await input.detach(first)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 1)
    await input.detach(second)
    inputAssertEqual(await input.statistics().activeHTTPRequests, 0)
  }
  func testSlowSubscriberWithoutBlockingOther() async throws {
    for slowKind in [LiveInputKind.livePlayback, .captureFeed] {
      let server = try HTTPFixtureServer(.persistentDelayed, size: 32768, initialBytes: 4096)
      defer { server.stop() }
      let input = try LiveInputSession(
        request: HTTPRequest(url: server.url, kind: .live),
        configuration: .init(
          maxTotalBytes: 4 * 1024 * 1024,
          liveReaderBytes: slowKind == .livePlayback ? 4096 : 65536,
          dvrIngressBytes: slowKind == .captureFeed ? 4096 : 65536))
      async let slowAttach = input.attach(slowKind)
      async let fastAttach = input.attach(slowKind == .livePlayback ? .captureFeed : .livePlayback)
      let (slow, fast) = try await (slowAttach, fastAttach)
      server.releaseDelayedBodies()
      var total = 0
      while total < server.body.count {
        guard case .bytes(let bytes, _) = await InputTestDriver.read(fast.driver) else {
          XCTFail("other consumer stopped with slow subscriber")
          break
        }
        total += bytes.count
      }
      XCTAssertEqual(total, server.body.count)
      if slowKind == .livePlayback {
        let (_, error) = await InputTestDriver.drain(slow.driver)
        XCTAssertEqual(error, .readerFellBehind)
      } else {
        guard case .bytes(let kept, let offset) = await InputTestDriver.read(slow.driver) else {
          XCTFail("capture failed instead of losing bytes")
          continue
        }
        XCTAssertEqual(offset, slow.startOffset)
        let deadline = ContinuousClock.now + .seconds(3)
        while await input.statistics().discardedCaptureBytes != server.body.count - kept.count,
          ContinuousClock.now < deadline
        { await Task.yield() }
        inputAssertEqual(
          await input.statistics().discardedCaptureBytes, server.body.count - kept.count)
      }
      await input.detach(slow)
      await input.detach(fast)
    }
  }
  func testCancelledSubscriberKeepsOtherOpenWaiter() async throws {
    let server = try HTTPFixtureServer(.persistent, size: 8192)
    defer { server.stop() }
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: HTTPRequest(
        url: server.url, kind: .live,
        headers: { await gate.headers() }), configuration: .init(maxTotalBytes: 4 * 1024 * 1024))
    let first = Task { try await input.attach(.livePlayback) }
    let second = Task { try await input.attach(.captureFeed) }
    let deadline = ContinuousClock.now + .seconds(2)
    while await input.statistics().reservedBytes != 65536 + 2 * 262144,
      ContinuousClock.now < deadline
    {
      await Task.yield()
    }
    inputAssertEqual(await input.statistics().reservedBytes, 65536 + 2 * 262144)
    first.cancel()
    await gate.release()
    do {
      _ = try await first.value
      XCTFail("cancelled subscriber admitted")
    } catch {}
    let lease = try await second.value
    XCTAssertEqual(server.requests.count, 1)
    inputAssertEqual(await gate.calls, 1)
    await input.detach(lease)
  }
  func testLastDetachJoinsOpenBeforeReopen() async throws {
    let server = try HTTPFixtureServer(.persistent, size: 8192)
    defer { server.stop() }
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: HTTPRequest(
        url: server.url, kind: .live,
        headers: { await gate.headers() }), configuration: .init(maxTotalBytes: 4 * 1024 * 1024))
    let first = Task { try await input.attach(.livePlayback) }
    while await gate.calls == 0 { await Task.yield() }
    first.cancel()
    while await input.statistics().activeHTTPRequests != 0 { await Task.yield() }
    let second = Task { try await input.attach(.livePlayback) }
    for _ in 0..<100 { await Task.yield() }
    inputAssertEqual(await gate.calls, 1)
    await gate.release()
    do {
      _ = try await first.value
      XCTFail("cancelled open admitted")
    } catch {}
    let lease = try await second.value
    inputAssertEqual(await gate.calls, 2)
    XCTAssertEqual(server.requests.count, 1)
    await input.detach(lease)
  }

}
