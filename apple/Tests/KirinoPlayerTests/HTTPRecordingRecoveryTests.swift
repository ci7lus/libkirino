// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class HTTPRecordingRecoveryTests: XCTestCase, @unchecked Sendable {
  func testInterruptedSegmentRecoversFromAcceptedByteAfterNormalSegment() async throws {
    let server = try HTTPFixtureServer(
      .shortRange, size: 32771,
      responseModes: [2: .rangeTruncated], maximumRangeBytes: 8192)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, failure) = await drain(input)
    XCTAssertEqual(bytes, server.body)
    XCTAssertNil(failure)
    let starts = [0, 8192, 12288, 20480, 28672]
    XCTAssertEqual(server.requests.count, starts.count)
    for (request, start) in zip(server.requests, starts) {
      XCTAssertTrue(request.lowercased().contains("range: bytes=\(start)-\r\n"))
    }
    XCTAssertEqual(server.bodyBytesSentByRequest.values.reduce(0, +), server.body.count)
    XCTAssertEqual(input.bytesFetched, server.body.count)
  }

  func testCompletedShortSegmentsDoNotConsumeInterruptionRetryBudget() async throws {
    let server = try HTTPFixtureServer(.shortRange, size: 32771)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 65536)
    defer { input.cancel() }
    _ = try await input.open()
    let joined = expectation(description: "all segments complete without consumer reads")
    Task {
      await input.join()
      joined.fulfill()
    }
    await fulfillment(of: [joined], timeout: 3)
    let (bytes, failure) = await drain(input)
    XCTAssertEqual(bytes, server.body)
    XCTAssertNil(failure)
    XCTAssertEqual(server.requests.count, 5)
  }

  func testEveryShortSegmentChecksIdentityAndRangeBeforeExposure() async throws {
    let target = try HTTPFixtureServer(.range, size: 65536)
    defer { target.stop() }
    for mode in [
      HTTPFixtureServer.Mode.reopenChanged, .reopenLength,
      .redirect, .sameOriginRedirect, .wrongRange, .ignored, .nonAuthoritative,
    ] {
      let server = try HTTPFixtureServer(
        .range, size: 65536, redirect: target.url,
        responseModes: [3: mode], maximumRangeBytes: 8192)
      defer { server.stop() }
      let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
      defer { input.cancel() }
      _ = try await input.open()
      let (bytes, failure) = await drain(input)
      XCTAssertEqual(bytes, server.body.prefix(16384), "\(mode)")
      inputAssertEqual(failure, mode == .wrongRange ? .ioError : .sourceChanged)
      XCTAssertEqual(server.requests.count, mode == .sameOriginRedirect ? 4 : 3, "\(mode)")
      inputAssertEqual(await InputTestDriver.read(input), .failure(failure ?? .ioError))
      await input.join()
    }
    XCTAssertEqual(target.requests.count, 1)
  }

  func testShortSegmentMayOmitETagAfterMatchingStrongIfRange() async throws {
    let server = try HTTPFixtureServer(
      .range, size: 32771,
      responseModes: [3: .conditionalRange], maximumRangeBytes: 8192)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    defer { input.cancel() }
    _ = try await input.open()
    let original = input.identityWitness
    let (bytes, failure) = await drain(input)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(input.identityWitness, original)
    XCTAssertEqual(server.requests.count, 5)
    for (index, request) in server.requests.enumerated() {
      XCTAssertTrue(request.lowercased().contains("range: bytes=\(index * 8192)-\r\n"))
      if index > 0 { XCTAssertTrue(request.lowercased().contains("if-range: \"fixture-v1\"\r\n")) }
    }
    XCTAssertEqual(input.bytesFetched, server.body.count)
    XCTAssertEqual(server.bodyBytesSentByRequest.values.reduce(0, +), server.body.count)
  }

  func testExcessBodyAfterShortSegmentsPreservesTerminalFailure() async throws {
    let server = try HTTPFixtureServer(
      .range, size: 65536,
      responseModes: [3: .overlongRange], maximumRangeBytes: 8192)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    defer { input.cancel() }
    _ = try await input.open()
    let first = await InputTestDriver.read(input, maximum: 13)
    inputAssertEqual(first, .bytes(server.body.prefix(13), offset: 0))
    let (bytes, failure) = await drain(input, startingAt: 13)
    XCTAssertEqual(bytes, server.body.subdata(in: 13..<24576))
    inputAssertEqual(failure, .ioError)
    inputAssertEqual(await InputTestDriver.read(input), .failure(.ioError))
    await input.join()
    XCTAssertEqual(server.requests.count, 3)
  }

  func testCancelBetweenShortSegmentsPreventsNextRequest() async throws {
    let server = try HTTPFixtureServer(.shortRange, size: 65536)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }))
    _ = try await input.open()
    try await waitUntil { await headers.calls == 2 }
    input.cancel()
    await headers.release()
    await input.join()
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    XCTAssertEqual(server.requests.count, 1)
  }

  func testSeekBetweenShortSegmentsDiscardsOldCursor() async throws {
    let server = try HTTPFixtureServer(.shortRange, size: 65536)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }))
    defer { input.cancel() }
    _ = try await input.open()
    try await waitUntil { await headers.calls == 2 }
    XCTAssertEqual(input.seek(32768, whence: KIRINO_SEEK_SET).actual_offset, 32768)
    await headers.release()
    let (bytes, failure) = await drain(input, startingAt: 32768)
    XCTAssertEqual(bytes, server.body.suffix(from: 32768))
    XCTAssertNil(failure)
    XCTAssertEqual(server.requests.count, 5)
    XCTAssertFalse(server.requests.contains { $0.lowercased().contains("range: bytes=8192-") })
    XCTAssertTrue(server.requests[1].lowercased().contains("authorization: bearer 3"))
  }

  func testShortSegmentCancellationJoinsWithFullBuffer() async throws {
    let server = try HTTPFixtureServer(.shortRange, size: 65536)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 4096)
    _ = try await input.open()
    try await waitUntil { input.peakBufferBytes == 4096 }
    input.cancel()
    let joined = expectation(description: "cancelled short segment joined")
    Task {
      await input.join()
      joined.fulfill()
    }
    await fulfillment(of: [joined], timeout: 3)
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    XCTAssertEqual(server.requests.count, 1)
  }

  func testFullRingDisconnectContinuesFromAcceptedBytes() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 128 * 1024, initialBytes: 32768)
    defer { server.stop() }
    let headers = RecoveryHeaders()
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), capacity: 8192)
    defer { input.cancel() }
    _ = try await input.open()
    try await waitUntil { input.peakBufferBytes == 8192 }
    server.disconnect()
    server.releaseDelayedBodies()
    XCTAssertEqual(server.requests.count, 1)
    let (bytes, failure) = await drain(input)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=32768-\r\n") == true)
    XCTAssertTrue(server.requests.last?.lowercased().contains("if-range: \"fixture-v1\"") == true)
    for (index, request) in server.requests.enumerated() {
      XCTAssertTrue(request.lowercased().contains("authorization: bearer \(index + 1)\r\n"))
    }
  }

  func testPrematureEOFRecoversContiguousBytes() async throws {
    let server = try HTTPFixtureServer(
      .rangeTruncated, size: 65536, initialBytes: 4096,
      reopenMode: .range)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 8192)
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, failure) = await drain(input)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=4096-\r\n") == true)
  }

  func testHeadersAndProducerBytesDoNotRenewNoReadRetryBudget() async throws {
    for prefix in [0, 4096] {
      let server = try HTTPFixtureServer(.rangeTruncated, size: 65536, initialBytes: prefix)
      defer { server.stop() }
      let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 16384)
      defer { input.cancel() }
      _ = try await input.open()
      let joined = expectation(description: "bounded recovery without reads")
      Task {
        await input.join()
        joined.fulfill()
      }
      await fulfillment(of: [joined], timeout: 3)
      XCTAssertEqual(server.requests.count, 2)
      XCTAssertEqual(input.bytesFetched, 2 * prefix)
      let (bytes, failure) = await drain(input)
      XCTAssertEqual(bytes, server.body.prefix(2 * prefix))
      inputAssertEqual(failure, .ioError)
    }
  }

  func testRecoveryRejectsChangedResponseBeforeExposingItsBytes() async throws {
    let target = try HTTPFixtureServer(.range, size: 131072)
    defer { target.stop() }
    for mode in [
      HTTPFixtureServer.Mode.reopenChanged, .reopenLength, .reopenIgnored,
      .reopenRedirect, .wrongRange,
    ] {
      let server = try HTTPFixtureServer(
        .rangeDelayed, size: 131072, redirect: target.url,
        initialBytes: 32768, reopenMode: mode)
      defer { server.stop() }
      let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 8192)
      defer { input.cancel() }
      _ = try await input.open()
      try await waitUntil { input.peakBufferBytes == 8192 }
      server.disconnect()
      let (bytes, failure) = await drain(input)
      XCTAssertEqual(bytes, server.body.prefix(32768))
      inputAssertEqual(failure, mode == .wrongRange ? .ioError : .sourceChanged)
      XCTAssertEqual(server.requests.count, 2)
    }
    XCTAssertEqual(target.requests.count, 1)
  }

  func testCancelWhileRefreshingRecoveryHeadersCannotRestartTransfer() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }))
    _ = try await input.open()
    server.disconnect()
    try await waitUntil { await headers.calls == 2 }
    input.cancel()
    await headers.release()
    await input.join()
    inputAssertEqual(await InputTestDriver.read(input), .failure(.cancelled))
    XCTAssertEqual(server.requests.count, 1)
  }

  func testSeekWhileRefreshingRecoveryHeadersOnlyInstallsSeekTransfer() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 131072, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }))
    defer { input.cancel() }
    _ = try await input.open()
    server.disconnect()
    try await waitUntil { await headers.calls == 2 }
    XCTAssertEqual(input.seek(65536, whence: KIRINO_SEEK_SET).actual_offset, 65536)
    server.releaseDelayedBodies()
    await headers.release()
    let (bytes, failure) = await drain(input, startingAt: 65536)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body.suffix(from: 65536))
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=65536-\r\n") == true)
    XCTAssertTrue(
      server.requests.last?.lowercased().contains("authorization: bearer 3\r\n") == true)
  }

  func testReadProgressAllowsLaterIndependentDisconnectRecovery() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 131072, initialBytes: 32768)
    defer { server.stop() }
    let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 8192)
    defer { input.cancel() }
    _ = try await input.open()
    try await waitUntil { input.peakBufferBytes == 8192 }
    server.disconnect()
    var bytes = Data()
    while bytes.count < 32768 + 4096 {
      let read = await InputTestDriver.read(input)
      guard case .bytes(let chunk, let offset) = read else {
        XCTFail("recording stopped before the second response supplied bytes: \(read)")
        return
      }
      XCTAssertEqual(offset, UInt64(bytes.count))
      bytes.append(chunk)
    }
    XCTAssertEqual(server.requests.count, 2)
    server.disconnect()
    server.releaseDelayedBodies()
    let (tail, failure) = await drain(input, startingAt: UInt64(bytes.count))
    XCTAssertNil(failure)
    bytes.append(tail)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 3)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=65536-\r\n") == true)
  }

  func testBoundedProbeShortBodyIsNotRecovered() async throws {
    let server = try HTTPFixtureServer(.rangeTruncated, size: 16384, initialBytes: 1024)
    defer { server.stop() }
    let input = HTTPInput(
      request: .init(url: server.url, kind: .recording),
      startOffset: 4096, rangeEnd: 8191)
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, failure) = await drain(input, startingAt: 4096)
    XCTAssertEqual(bytes, server.body.subdata(in: 4096..<5120))
    inputAssertEqual(failure, .ioError)
    XCTAssertEqual(server.requests.count, 1)
  }

  func testPriorIdentityDoesNotRecoverTransferWithoutValidatedResponse() async throws {
    let server = try HTTPFixtureServer(.disconnectBeforeHeaders, size: 65536)
    defer { server.stop() }
    let headers = RecoveryHeaders()
    let expected = HTTPIdentityWitness(
      validator: nil, byteLength: 65536,
      rangeValidated: true, representationURL: server.url)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), expected: expected)
    defer { input.cancel() }
    do {
      _ = try await input.open()
      XCTFail("headerless transfer opened")
    } catch { XCTAssertNotNil(error as? HTTPOpenFailure) }
    let calls = await headers.calls
    XCTAssertEqual(calls, 1)
    inputAssertEqual(await InputTestDriver.read(input), .failure(.ioError))
  }

  func testAuthenticationAndExcessBodyFailuresDoNotRecoverAgain() async throws {
    for mode in [HTTPFixtureServer.Mode.unauthorized, .overlongRange] {
      let server = try HTTPFixtureServer(
        .rangeDelayed, size: 65536, initialBytes: 32768,
        reopenMode: mode)
      defer { server.stop() }
      let input = HTTPInput(request: .init(url: server.url, kind: .recording), capacity: 8192)
      defer { input.cancel() }
      _ = try await input.open()
      try await waitUntil { input.peakBufferBytes == 8192 }
      server.disconnect()
      let (bytes, failure) = await drain(input)
      inputAssertEqual(failure, .ioError)
      XCTAssertEqual(bytes, mode == .unauthorized ? server.body.prefix(32768) : server.body)
      XCTAssertEqual(server.requests.count, 2)
    }
  }

  func testReadStallContinuesFromAcceptedBytesWithoutLoss() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), capacity: 8192,
      readStallRecoveryDelay: .milliseconds(100))
    defer { input.cancel() }
    _ = try await input.open()
    let reading = Task { await self.drain(input) }
    try await waitUntil { await headers.calls == 2 }
    server.releaseDelayedBodies()
    await headers.release()
    let (bytes, failure) = await reading.value
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=4096-\r\n") == true)
  }

  func testReadStallPreservesPartialCoalescingBytes() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), capacity: 8192, coalescingReads: true,
      readStallRecoveryDelay: .milliseconds(100))
    defer { input.cancel() }
    _ = try await input.open()
    let reading = Task { await self.drain(input, maximum: 8192) }
    try await waitUntil { await headers.calls == 2 }
    server.releaseDelayedBodies()
    await headers.release()
    let (bytes, failure) = await reading.value
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=4096-\r\n") == true)
  }

  func testReadStallDoesNotInterruptFullBufferWithoutReader() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 32768)
    defer { server.stop() }
    let input = HTTPInput(
      request: .init(url: server.url, kind: .recording), capacity: 4096,
      readStallRecoveryDelay: .milliseconds(50))
    defer { input.cancel() }
    _ = try await input.open()
    try await waitUntil { input.peakBufferBytes == 4096 }
    try await Task.sleep(for: .milliseconds(150))
    XCTAssertEqual(server.requests.count, 1)
    server.releaseDelayedBodies()
    let (bytes, failure) = await drain(input)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body)
    XCTAssertEqual(server.requests.count, 1)
  }

  func testCancelWinsDuringStallRecoveryHeaderRefresh() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), readStallRecoveryDelay: .milliseconds(50))
    _ = try await input.open()
    let reading = Task { await self.drain(input) }
    try await waitUntil { await headers.calls == 2 }
    input.cancel()
    await headers.release()
    await input.join()
    let (_, failure) = await reading.value
    XCTAssertEqual(failure, .cancelled)
    XCTAssertEqual(server.requests.count, 1)
  }

  func testSeekWinsDuringStallRecoveryHeaderRefresh() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 131072, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), readStallRecoveryDelay: .milliseconds(50))
    defer { input.cancel() }
    _ = try await input.open()
    guard case .bytes = await InputTestDriver.read(input) else {
      XCTFail("expected initial bytes")
      return
    }
    let oldReading = Task { await InputTestDriver.read(input) }
    try await waitUntil { await headers.calls == 2 }
    XCTAssertEqual(input.seek(65536, whence: KIRINO_SEEK_SET).actual_offset, 65536)
    server.releaseDelayedBodies()
    await headers.release()
    _ = await oldReading.value
    let (bytes, failure) = await drain(input, startingAt: 65536)
    XCTAssertNil(failure)
    XCTAssertEqual(bytes, server.body.suffix(from: 65536))
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests.last?.lowercased().contains("range: bytes=65536-\r\n") == true)
  }

  func testOldTransferActivityDoesNotImmediatelyInterruptNewRead() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let headers = RecoveryHeaders(holdRecovery: true)
    let input = HTTPInput(
      request: .init(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), readStallRecoveryDelay: .milliseconds(200))
    defer { input.cancel() }
    _ = try await input.open()
    try await waitUntil { input.peakBufferBytes >= 4096 }
    try await Task.sleep(for: .milliseconds(250))
    guard case .bytes = await InputTestDriver.read(input) else {
      XCTFail("expected initial bytes")
      return
    }
    let reading = Task { await InputTestDriver.read(input) }
    try await waitUntil { input.waitingReaders > 0 }
    try await Task.sleep(for: .milliseconds(30))
    let calls = await headers.calls
    XCTAssertEqual(calls, 1)
    input.cancel()
    await headers.release()
    _ = await reading.value
  }

  func testRepeatedReadStallsWithoutConsumerProgressRemainBounded() async throws {
    // Each response contributes a partial queue, but neither satisfies this
    // coalescing read. Producer bytes alone must not renew the retry budget.
    let server = try HTTPFixtureServer(.rangeDelayed, size: 65536, initialBytes: 4096)
    defer { server.stop() }
    let input = HTTPInput(
      request: .init(url: server.url, kind: .recording),
      capacity: 16384, coalescingReads: true, readStallRecoveryDelay: .milliseconds(50))
    defer { input.cancel() }
    _ = try await input.open()
    let (bytes, failure) = await drain(input, maximum: 16384)
    XCTAssertEqual(bytes, server.body.prefix(8192))
    XCTAssertEqual(failure, .ioError)
    XCTAssertEqual(server.requests.count, 2)
  }

  private func waitUntil(_ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while !(await condition()) {
      guard ContinuousClock.now < deadline else {
        XCTFail("recovery condition did not become observable")
        throw URLError(.timedOut)
      }
      await Task.yield()
    }
  }

  private func drain(_ input: HTTPInput, startingAt start: UInt64 = 0, maximum: Int = 4096) async
    -> (Data, InputFailure?)
  {
    var bytes = Data()
    while true {
      switch await InputTestDriver.read(input, maximum: maximum) {
      case .bytes(let chunk, let offset):
        XCTAssertEqual(offset, start + UInt64(bytes.count))
        bytes.append(chunk)
      case .control: continue
      case .end: return (bytes, nil)
      case .failure(let failure): return (bytes, failure)
      }
    }
  }
}

private actor RecoveryHeaders {
  private(set) var calls = 0
  private let holdRecovery: Bool
  private var pending: CheckedContinuation<Void, Never>?
  init(holdRecovery: Bool = false) { self.holdRecovery = holdRecovery }
  func next() async -> [String: String] {
    calls += 1
    let value = calls
    if holdRecovery && value == 2 {
      await withCheckedContinuation { pending = $0 }
    }
    return ["Authorization": "Bearer \(value)"]
  }
  func release() {
    pending?.resume()
    pending = nil
  }
}
