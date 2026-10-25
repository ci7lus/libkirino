// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class HTTPInputTests: XCTestCase, @unchecked Sendable {
  func testIgnoredRangeDoesNotOpenDurationConnection() async throws {
    let server = try HTTPFixtureServer(.ignored, size: 8192)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    do {
      let probe = try await prepared.open(purpose: .durationProbe)
      probe.driver.cancel()
      XCTFail("duration opened without validated Range support")
    } catch { inputAssertEqual(error as? InputFailure, .unsupported) }
    inputAssertEqual(server.requests.count, 1)
  }
  func testPreparedRecordingChecksFreshConnections() async throws {
    for mode in [HTTPFixtureServer.Mode.reopenChanged, .reopenLength, .reopenIgnored] {
      let server = try HTTPFixtureServer(mode, size: 8192)
      defer { server.stop() }
      let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
      let initial = try await prepared.open(purpose: .prepare)
      initial.driver.cancel()
      do {
        let changed = try await prepared.open(purpose: .recordingSeek)
        changed.driver.cancel()
        XCTFail("changed recording accepted as the same source")
      } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
      inputAssertEqual(server.requests.count, 2)
      inputAssertTrue(server.requests.last!.lowercased().contains("if-range: \"fixture-v1\""))
    }
  }
  func testPreparedIdentityAndUncertainValidator() async throws {
    let server = try HTTPFixtureServer(.noValidator, size: 8192)
    defer { server.stop() }
    let counter = HeaderCounter()
    let request = HTTPRequest(
      url: server.url, kind: .recording,
      headers: {
        ["X-Open": String(await counter.next())]
      })
    let prepared = try PreparedSource(.http(request))
    let first = try await prepared.open(purpose: .prepare)
    inputAssertEqual(first.identityEvidence.confidence, .uncertain)
    first.driver.cancel()
    let second = try await prepared.open(purpose: .recordingSeek)
    defer { second.driver.cancel() }
    inputAssertEqual(first.sourceID, second.sourceID)
    inputAssertTrue(first.observation.acquisitionEpoch != second.observation.acquisitionEpoch)
    inputAssertEqual(second.identityEvidence.confidence, .uncertain)
    let fresh = try PreparedSource(.http(request))
    let third = try await fresh.open(purpose: .prepare)
    defer { third.driver.cancel() }
    inputAssertTrue(first.sourceID != third.sourceID)
    inputAssertEqual(server.requests.count, 3)
    for (index, text) in server.requests.enumerated() {
      inputAssertTrue(text.lowercased().contains("x-open: \(index + 1)"))
    }
  }
  func testPreparedLiveReconnectCreatesFreshSource() async throws {
    let server = try HTTPFixtureServer(.delayed, size: 8192)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .live)))
    let initial = try await prepared.open(purpose: .prepare)
    initial.driver.cancel()
    let reconnect = try await prepared.open(purpose: .liveReconnect)
    defer { reconnect.driver.cancel() }
    inputAssertTrue(initial.sourceID != reconnect.sourceID)
    inputAssertEqual(reconnect.sourceID, prepared.sourceID)
    inputAssertFalse(prepared.capabilities(for: reconnect).finite)
    inputAssertEqual(server.requests.count, 2)
    inputAssertFalse(server.requests.contains { $0.lowercased().contains("\r\nrange:") })
  }
  func testRangeReadSeekAndExactEOF() async throws {
    let server = try HTTPFixtureServer(.range, size: 150003)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    inputAssertEqual(
      try await input.open(), InputCapabilities(finite: true, seekable: true, length: 150003))
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13),
      .bytes(server.body.prefix(13), offset: 0))
    inputAssertEqual(input.seek(100000, whence: KIRINO_SEEK_SET).actual_offset, 100000)
    let (tail, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    inputAssertEqual(tail, server.body.suffix(from: 100000))
    inputAssertEqual(input.seek(0, whence: KIRINO_SEEK_END).actual_offset, 150003)
    inputAssertEqual(await InputTestDriver.read(input), .end)
    inputAssertTrue(
      server.requests.contains { $0.lowercased().contains("if-range: \"fixture-v1\"") })
  }

  func testSequentialRecordingUsesOneOpenEndedRequest() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024 + 31)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 1)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=0-\r\n"))
    XCTAssertLessThanOrEqual(input.peakBufferBytes, 65536)
  }

  func testBoundedTailStartsAtOffsetWithoutOpeningHead() async throws {
    let server = try HTTPFixtureServer(.range, size: 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      startOffset: 900000, rangeEnd: 999999)
    defer { input.cancel() }
    let capabilities = try await input.open()
    XCTAssertEqual(capabilities.length, UInt64(server.body.count))
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13),
      .bytes(server.body.subdata(in: 900000..<900013), offset: 900000))
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertNil(error)
    XCTAssertEqual(bytes, server.body.subdata(in: 900013..<1_000_000))
    XCTAssertEqual(server.requests.count, 1)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=900000-999999\r\n"))
  }

  func testBoundedTailRejectsIgnoredRangeWithoutExposure() async throws {
    let server = try HTTPFixtureServer(.ignored)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      startOffset: 4096, rangeEnd: 8191)
    defer { input.cancel() }
    do {
      _ = try await input.open()
      XCTFail("ignored tail range accepted")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    inputAssertEqual(await InputTestDriver.read(input), .failure(.ioError))
    await input.join()
    XCTAssertEqual(server.requests.count, 1)
  }

  func testOpenEndedRecordingExposesPrefixBeforeResponseCompletes() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    _ = try await input.open()
    inputAssertEqual(await InputTestDriver.read(input), .bytes(server.body.prefix(4096), offset: 0))
    XCTAssertEqual(server.requests.count, 1)
    input.cancel()
    await input.join()
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
  }

  func testCancelJoinsWhileDelegateWaitsForFullRing() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording), capacity: 4096)
    _ = try await input.open()
    let deadline = ContinuousClock.now + .seconds(2)
    while input.peakBufferBytes < 4096, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertEqual(input.peakBufferBytes, 4096)
    let joined = expectation(description: "full-ring producer joined")
    input.cancel()
    Task {
      await input.join()
      joined.fulfill()
    }
    await fulfillment(of: [joined], timeout: 2)
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    XCTAssertEqual(server.requests.count, 1)
  }

  func testRangeIgnoredStaysStreamingAndBounded() async throws {
    let server = try HTTPFixtureServer(.ignored, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(
      request: HTTPRequest(url: server.url, kind: .recording), capacity: 32768)
    defer { input.cancel() }
    let capabilities = try await input.open()
    inputAssertFalse(capabilities.seekable)
    let first = await InputTestDriver.read(input, maximum: 1)
    inputAssertEqual(first, .bytes(Data([0]), offset: 0))
    XCTAssertLessThan(input.bytesFetched, server.body.count)
    XCTAssertLessThanOrEqual(input.peakBufferBytes, 32768)
    inputAssertEqual(input.seek(1000, whence: KIRINO_SEEK_SET).status, KIRINO_UNSUPPORTED)
    inputAssertEqual(server.requests.count, 1)
  }

  func testCancelUnblocksDelayedRead() async throws {
    let server = try HTTPFixtureServer(.delayed)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    _ = try await input.open()
    let prefix = await InputTestDriver.read(input)
    inputAssertEqual(prefix, .bytes(server.body.prefix(4096), offset: 0))
    let reading = Task { await InputTestDriver.read(input) }
    input.cancel()
    inputAssertEqual(await reading.value, .failure(.cancelled))
  }

  func testTruncatedRecordingAndLiveEndAreIOErrors() async throws {
    for (mode, kind) in [
      (HTTPFixtureServer.Mode.truncated, HTTPRequest.Kind.recording), (.live, .live),
    ] {
      let server = try HTTPFixtureServer(mode, size: 8192)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: kind))
      _ = try await input.open()
      var prefix = Data()
      if mode == .truncated {
        let first = await InputTestDriver.read(input)
        inputAssertEqual(first, .bytes(server.body.prefix(4096), offset: 0))
        prefix = server.body.prefix(4096)
        server.disconnect()
      }
      let (bytes, error) = await InputTestDriver.drain(input)
      inputAssertFalse((prefix + bytes).isEmpty)
      inputAssertEqual(error, .ioError)
      input.cancel()
      server.stop()
    }
  }

  func testOverlongRangeExposesOnlyValidatedPrefixThenFails() async throws {
    let server = try HTTPFixtureServer(.overlongRange, size: 8192)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    XCTAssertEqual(bytes, server.body)
    inputAssertEqual(error, .ioError)
    await input.join()
  }

  func testInvalidRangesAndHeadersFailBeforeExposure() async throws {
    for mode in [HTTPFixtureServer.Mode.wrongRange, .shortRange, .unsatisfied] {
      let server = try HTTPFixtureServer(mode)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
      do {
        _ = try await input.open()
        XCTFail("invalid range accepted")
      } catch { inputAssertEqual(error as? InputFailure, .ioError) }
      input.cancel()
      server.stop()
    }
    let server = try HTTPFixtureServer(.range)
    defer { server.stop() }
    for headers in [["Range": "bytes=0-1"], ["X-Test": "a\r\nb"], ["A": "a", "a": "b"]] {
      let input = HTTPInput(
        request: HTTPRequest(url: server.url, kind: .recording, headers: { headers }))
      do {
        _ = try await input.open()
        XCTFail("invalid headers accepted")
      } catch { inputAssertEqual(error as? InputFailure, .invalidRequest) }
      input.cancel()
    }
    inputAssertTrue(server.requests.isEmpty)
  }

  func testHeaderProviderFailureAndOpenCancellation() async throws {
    let server = try HTTPFixtureServer(.range)
    defer { server.stop() }
    let bad = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording, headers: { throw InputFailure.ioError }))
    do {
      _ = try await bad.open()
      XCTFail("provider failure ignored")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    bad.cancel()
    let entered = expectation(description: "header provider entered")
    let release = HeaderGate()
    let input = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          entered.fulfill()
          await release.wait()
          return [:]
        }))
    let opening = Task { try await input.open() }
    await fulfillment(of: [entered], timeout: 2)
    input.cancel()
    do {
      _ = try await opening.value
      XCTFail("cancelled open succeeded")
    } catch { inputAssertEqual(error as? InputFailure, .cancelled) }
    await release.signal()
    inputAssertTrue(server.requests.isEmpty)
  }

  func testCancelWhileWaitingForHTTPResponse() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let requested = expectation(description: "HTTP request received")
    server.onRequest = { requested.fulfill() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    let opening = Task { try await input.open() }
    await fulfillment(of: [requested], timeout: 3)
    input.cancel()
    do {
      _ = try await opening.value
      XCTFail("open ignored cancellation")
    } catch { inputAssertEqual(error as? InputFailure, .cancelled) }
  }

  func testCancellationRacingRequestCreationLeavesNoConnection() async throws {
    let server = try HTTPFixtureServer(.persistent, body: Data(repeating: 0, count: 8192))
    defer { server.stop() }
    for _ in 0..<64 {
      let release = HeaderGate()
      let entered = expectation(description: "headers entered")
      let input = HTTPInput(
        request: HTTPRequest(
          url: server.url, kind: .live,
          headers: {
            entered.fulfill()
            await release.wait()
            return [:]
          }))
      let opening = Task { try await input.open() }
      await fulfillment(of: [entered], timeout: 2)
      let cancel = Task.detached {
        await release.signal()
        await Task.yield()
        input.cancel()
      }
      _ = try? await opening.value
      await cancel.value
      inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while server.activeConnections > 0 && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertEqual(server.activeConnections, 0)
  }

  func testFiniteStreamingEOFIncludingEmptyRecording() async throws {
    for size in [0, 31] {
      let server = try HTTPFixtureServer(.ignored, size: size)
      let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
      inputAssertEqual(
        try await input.open(),
        InputCapabilities(finite: true, seekable: false, length: UInt64(size))
      )
      let (bytes, error) = await InputTestDriver.drain(input)
      inputAssertEqual(bytes, server.body)
      XCTAssertNil(error)
      input.cancel()
      server.stop()
    }
  }

  func testRepresentationChangeRejectedAndHeadersRefreshPerRequest() async throws {
    let server = try HTTPFixtureServer(.changed, size: 100000)
    defer { server.stop() }
    let counter = HeaderCounter()
    let input = HTTPInput(
      request: HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          ["X-Fixture-Token": String(await counter.next())]
        }))
    defer { input.cancel() }
    _ = try await input.open()
    inputAssertEqual(
      await InputTestDriver.read(input, maximum: 13), .bytes(server.body.prefix(13), offset: 0))
    inputAssertEqual(input.seek(65536, whence: KIRINO_SEEK_SET).actual_offset, 65536)
    let (bytes, error) = await InputTestDriver.drain(input)
    inputAssertTrue(bytes.isEmpty)
    inputAssertEqual(error, .sourceChanged)
    inputAssertEqual(server.requests.count, 2)
    inputAssertTrue(server.requests[0].lowercased().contains("x-fixture-token: 1"))
    inputAssertTrue(server.requests[1].lowercased().contains("x-fixture-token: 2"))
  }

  func testLastNativeSourceReleaseReleasesHTTPFacade() async throws {
    let server = try HTTPFixtureServer(.ignored)
    defer { server.stop() }
    var input: HTTPInput? = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    weak var owner = input
    _ = try await input!.open()
    var native: NativeInput? = try NativeInput(input!)
    input = nil
    XCTAssertNotNil(owner)
    native = nil
    XCTAssertNil(owner)
    owner = nil
    XCTAssertNil(native)
  }

  func testCrossOriginRedirectDropsApplicationHeaders() async throws {
    let target = try HTTPFixtureServer(.range, size: 31)
    let redirect = try HTTPFixtureServer(.redirect, size: 0, redirect: target.url)
    defer {
      target.stop()
      redirect.stop()
    }
    let input = HTTPInput(
      request: HTTPRequest(
        url: redirect.url, kind: .recording,
        headers: {
          ["X-Fixture-Token": "fixture-secret"]
        }))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, error) = await InputTestDriver.drain(input)
    inputAssertEqual(bytes, target.body)
    XCTAssertNil(error)
    inputAssertEqual(redirect.requests.count, 1)
    inputAssertEqual(target.requests.count, 1)
    inputAssertTrue(
      redirect.requests[0].lowercased().contains("x-fixture-token: fixture-secret"))
    inputAssertFalse(target.requests[0].lowercased().contains("x-fixture-token:"))
    inputAssertTrue(target.requests[0].lowercased().contains("range: bytes=0-"))
  }
}

private actor HeaderGate {
  private var continuation: CheckedContinuation<Void, Never>?
  private var signalled = false
  func wait() async { if !signalled { await withCheckedContinuation { continuation = $0 } } }
  func signal() {
    signalled = true
    continuation?.resume()
    continuation = nil
  }
}

private actor HeaderCounter {
  private var count = 0
  func next() -> Int {
    count += 1
    return count
  }
}
