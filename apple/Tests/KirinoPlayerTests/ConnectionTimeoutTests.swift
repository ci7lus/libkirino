// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class ConnectionTimeoutTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func output() -> AppleOutput {
    let backend = FakeOutput()
    backend.autoComplete = true
    return AppleOutput(backend: backend)
  }

  func testDefaultAndFractionalMillisecondBudgets() {
    XCTAssertEqual(PlaybackLimits().maxPrepareMilliseconds, 60000)
    XCTAssertEqual(PlaybackLimits(connectionTimeout: .seconds(90)).maxPrepareMilliseconds, 90000)
    XCTAssertEqual(PlaybackLimits(connectionTimeout: .microseconds(1001)).maxPrepareMilliseconds, 2)
    XCTAssertEqual(PlaybackLimits(connectionTimeout: .milliseconds(1)).maxPrepareMilliseconds, 1)
    XCTAssertEqual(
      PlaybackLimits(connectionTimeout: .milliseconds(Int64(UInt32.max))).maxPrepareMilliseconds,
      UInt32.max)
    XCTAssertEqual(PlaybackLimits().maxRecoveryMilliseconds, 5000)
  }

  func testConfiguredDeadlineCancelsHTTPPreparation() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let limits = PlaybackLimits(connectionTimeout: .milliseconds(100))
    let output = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { MediaWorker(limits: limits) })
    do {
      _ = try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
      XCTFail("preparation exceeded its deadline")
    } catch { XCTAssertEqual(error as? PlaybackFailure, .limit) }
    let drained = ContinuousClock.now + .seconds(2)
    while await session.activeWorkers > 0 || server.peerCloseCount == 0,
      ContinuousClock.now < drained
    {
      await Task.yield()
    }
    inputAssertEqual(await session.activeWorkers, 0)
    XCTAssertGreaterThan(server.peerCloseCount, 0)
    await session.stop()
  }

  func testStopCancelsLongConfiguredPreparation() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let limits = PlaybackLimits(connectionTimeout: .seconds(90))
    let output = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { MediaWorker(limits: limits) })
    let task = Task {
      try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    }
    let deadline = ContinuousClock.now + .seconds(2)
    while await session.activeWorkers == 0, ContinuousClock.now < deadline { await Task.yield() }
    guard await session.activeWorkers > 0 else {
      task.cancel()
      await session.stop()
      XCTFail("worker did not start")
      return
    }
    await session.stop()
    do {
      _ = try await task.value
      XCTFail("stop did not cancel prepare")
    } catch {
      XCTAssertEqual(error as? PlaybackFailure, .cancelled)
    }
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testCustomDeadlineAllowsSlowerPreparation() async throws {
    let limits = PlaybackLimits(connectionTimeout: .milliseconds(500))
    let worker = FakeMediaWorker(startDelay: 0.2)
    let output = await output()
    let session = PlaybackSession(output: output, limits: limits, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    inputAssertEqual(await session.state, .ready)
    await session.stop()
  }

  func testDefaultAllowsPreparationPastFiveSeconds() async throws {
    let worker = FakeMediaWorker(startDelay: 5.2)
    let output = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    inputAssertEqual(await session.state, .ready)
    await session.stop()
  }
}
