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

  private func checkCancellationDuringRecordingOriginWait(stop: Bool) async throws {
    let worker = FakeMediaWorker()
    let session = PlaybackSession(output: await output(), workerFactory: { worker })
    let source = try PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture")))
    let preparation = Task { try await session.prepare(source) }
    let deadline = ContinuousClock.now + .seconds(2)
    while ContinuousClock.now < deadline {
      let state = await session.state
      if state != .idle && state != .preparing { break }
      try await Task.sleep(for: .milliseconds(1))
    }
    inputAssertEqual(await session.state, .ready)
    if stop { await session.stop() } else { preparation.cancel() }
    do {
      _ = try await preparation.value
      XCTFail("cancelled prepare returned a catalog")
    } catch {
      XCTAssertEqual(error as? PlaybackFailure, .cancelled)
    }
    inputAssertEqual(await session.state, .idle)
    let retirementDeadline = ContinuousClock.now + .seconds(2)
    while await session.activeWorkers > 0, ContinuousClock.now < retirementDeadline {
      try await Task.sleep(for: .milliseconds(1))
    }
    inputAssertEqual(await session.activeWorkers, 0)
    await session.stop()
  }

  func testStopDuringRecordingOriginWaitCancelsPrepare() async throws {
    try await checkCancellationDuringRecordingOriginWait(stop: true)
  }

  func testTaskCancellationDuringRecordingOriginWaitCancelsPrepare() async throws {
    try await checkCancellationDuringRecordingOriginWait(stop: false)
  }

  func testFailedDVRStartupDoesNotCompletePreparation() async throws {
    let worker = FakeMediaWorker(finite: false, seekable: false)
    let session = PlaybackSession(output: await output(), workerFactory: { worker })
    let request = HTTPRequest(url: URL(string: "http://127.0.0.1:1/unused")!, kind: .live)
    let source = try PlaybackSourceContext(.http(request))
    var limits = DVRResourceLimits()
    limits.indexEntries = 0
    let events = await session.events()
    do {
      _ = try await session.prepare(
        source,
        buffering: .init(pastBufferBytes: 1024 * 1024, futureBufferBytes: 0), resourceLimits: limits
      )
      XCTFail("invalid DVR configuration was accepted")
    } catch let error as DVRFailure {
      XCTAssertEqual(error.context.stage, .nativeCreate)
    }
    inputAssertEqual(await session.state, .idle)
    inputAssertTrue(await session.catalogSnapshot == nil)
    inputAssertTrue(await session.dvrSession == nil)
    inputAssertEqual(await session.activeWorkers, 0)
    await session.stop()
    var iterator = events.makeAsyncIterator()
    _ = await iterator.next()
    while let event = await iterator.next(), event != .state(.idle) {
      XCTAssertNotEqual(event, .state(.ready))
    }
  }

  func testTaskCancellationWhileStartingDVRCaptureCancelsPrepare() async throws {
    let worker = FakeMediaWorker(finite: false, seekable: false)
    let session = PlaybackSession(output: await output(), workerFactory: { worker })
    let requestingHeaders = expectation(description: "DVR is opening the shared live input")
    let request = HTTPRequest(
      url: URL(string: "http://127.0.0.1:1/unused")!, kind: .live,
      headers: {
        requestingHeaders.fulfill()
        try await Task.sleep(for: .seconds(60))
        return [:]
      })
    let source = try PlaybackSourceContext(.http(request))
    let preparation = Task {
      try await session.prepare(
        source, buffering: .init(pastBufferBytes: 1024 * 1024, futureBufferBytes: 0))
    }
    await fulfillment(of: [requestingHeaders], timeout: 2)
    inputAssertEqual(await session.state, .preparing)
    preparation.cancel()
    do {
      _ = try await preparation.value
      XCTFail("cancelled DVR prepare returned a catalog")
    } catch {
      XCTAssertEqual(error as? PlaybackFailure, .cancelled)
    }
    inputAssertEqual(await session.state, .idle)
    inputAssertTrue(await session.dvrSession == nil)
    await session.stop()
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
