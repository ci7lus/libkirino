// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class HTTPRecordingProbeTests: XCTestCase, @unchecked Sendable {
  private func read(_ input: any InputDriver, count: Int, offset: UInt64 = 0) throws -> Data {
    var result = Data()
    while result.count < count {
      switch input.read(min(65536, count - result.count)) {
      case .bytes(let bytes, let position):
        XCTAssertEqual(position, offset + UInt64(result.count))
        result.append(bytes)
      case .control: continue
      case .end: throw InputFailure.ioError
      case .failure(let error): throw error
      }
    }
    return result
  }

  func testProbeRateBurstRemainsBoundedAfterIdle() async throws {
    let pacer = RecordingProbePacer()
    for _ in 0..<2 {
      try await Task.sleep(for: .milliseconds(100))
      XCTAssertEqual(pacer.acquire(65536), 65536)
      let started = ContinuousClock.now
      XCTAssertEqual(pacer.acquire(65536), 65536)
      XCTAssertGreaterThan(started.duration(to: .now), .milliseconds(20))
    }
    pacer.cancel()
    XCTAssertEqual(pacer.acquire(1), 0)
  }

  func testProbeHeadReplayPreservesPrimaryBytesWithAndWithoutCache() async throws {
    for cached in [false, true] {
      let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
      defer { server.stop() }
      let prepared = try PreparedSource(
        .http(HTTPRequest(url: server.url, kind: .recording)),
        buffering: cached
          ? .init(
            buffers: .init(
              pastBufferBytes: 1024 * 1024, futureBufferBytes: 65536)) : nil)
      let primary = try await prepared.open(purpose: .prepare)
      let probe = try await prepared.openDurationProbe(for: primary)
      let first = try read(primary.driver, count: 137)
      XCTAssertEqual(first, server.body.prefix(137))
      XCTAssertEqual(try read(probe.driver, count: 128 * 1024), server.body.prefix(128 * 1024))
      probe.driver.cancel()
      await probe.driver.join()
      XCTAssertEqual(
        try read(primary.driver, count: 256 * 1024, offset: 137),
        server.body.subdata(in: 137..<(137 + 256 * 1024)))
      XCTAssertEqual(server.requests.count, 1)
      XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=0-\r\n"))
      primary.driver.cancel()
      await primary.driver.join()
      await prepared.shutdown()
    }
  }

  func testCancellingBlockedHeadProbePreservesBorrowedPrefixAndConnection() async throws {
    let server = try HTTPFixtureServer(.rangeDelayed, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let prepared = try PreparedSource(
      .http(HTTPRequest(url: server.url, kind: .recording)), capacity: 4096)
    let primary = try await prepared.open(purpose: .prepare)
    let http = try XCTUnwrap(primary.driver as? HTTPInput)
    let probe = try await prepared.openDurationProbe(for: primary)
    let reading = Task.detached { probe.driver.read(32768) }
    let deadline = ContinuousClock.now + .seconds(1)
    while http.waitingReaders == 0, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertGreaterThan(http.waitingReaders, 0)
    probe.driver.cancel()
    inputAssertEqual(await reading.value, .failure(.cancelled))
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 4096), server.body.prefix(4096))
    server.releaseDelayedBodies()
    XCTAssertEqual(
      try read(primary.driver, count: 16384, offset: 4096),
      server.body.subdata(in: 4096..<20480))
    XCTAssertEqual(server.requests.count, 1)
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testTailRereadUsesOneBoundedRequestAndDoesNotSeekPrimary() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    let start = server.body.count - 256 * 1024
    XCTAssertEqual(probe.driver.seek(-Int64(256 * 1024), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    let forward = start + 128 * 1024
    XCTAssertEqual(probe.driver.seek(Int64(forward), whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 32768, offset: UInt64(forward)),
      server.body.subdata(in: forward..<(forward + 32768)))
    XCTAssertEqual(probe.driver.seek(Int64(start), whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 256 * 1024, offset: UInt64(start)),
      server.body.suffix(256 * 1024))
    XCTAssertEqual(probe.driver.seek(Int64(start), whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 32768, offset: UInt64(start)),
      server.body.subdata(in: start..<(start + 32768)))
    XCTAssertEqual(probe.driver.seek(700000, whence: KIRINO_SEEK_SET).status, KIRINO_UNSUPPORTED)
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 128 * 1024), server.body.prefix(128 * 1024))
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(
      server.requests[1].lowercased().contains(
        "range: bytes=\(start)-\(server.body.count - 1)\r\n"))
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testOverlappingTailUsesExplicitEndSeekAndOneValidatedResponse() async throws {
    let server = try HTTPFixtureServer(.noValidator, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(
      probe.driver.seek(-Int64(server.body.count), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(probe.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(
      server.requests[1].lowercased().contains("range: bytes=0-\(server.body.count - 1)\r\n"))
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 65536), server.body.prefix(65536))
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testSmallResourceHeadIncludesBytesAfter512KiBWithoutTail() async throws {
    let server = try HTTPFixtureServer(.range, size: 800000)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    XCTAssertEqual(try read(probe.driver, count: server.body.count), server.body)
    XCTAssertEqual(probe.driver.read(1), .end)
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: server.body.count), server.body)
    XCTAssertEqual(server.requests.count, 1)
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testUnverifiedInitializationRewindReusesMoreThanDurationHead() async throws {
    let server = try HTTPFixtureServer(.noValidator, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let input = HTTPInput(request: HTTPRequest(url: server.url, kind: .recording))
    _ = try await input.open()
    let bootstrap = try HTTPRecordingBootstrap(input: input)
    input.installRecordingBootstrap(bootstrap)
    let consumed = 1536 * 1024
    XCTAssertEqual(try read(input, count: consumed), server.body.prefix(consumed))
    XCTAssertEqual(input.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(try read(input, count: 4096), server.body.prefix(4096))
    bootstrap.finishInitialization()
    XCTAssertEqual(
      try read(input, count: consumed, offset: 4096),
      server.body.subdata(in: 4096..<(4096 + consumed)))
    XCTAssertThrowsError(try bootstrap.makeProbe())
    XCTAssertEqual(server.requests.count, 1)
    input.cancel()
    await input.join()
  }

  func testInitializationBeyondRetentionInvalidatesOnlyOptionalProbe() async throws {
    let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
    defer { server.stop() }
    let request = HTTPRequest(url: server.url, kind: .recording)
    let input = HTTPInput(request: request)
    _ = try await input.open()
    let bootstrap = try HTTPRecordingBootstrap(
      input: input,
      maximumInitializationBytes: 65536,
      tailFactory: { start, end in HTTPInput(request: request, startOffset: start, rangeEnd: end) })
    input.installRecordingBootstrap(bootstrap)
    let probe = try bootstrap.makeProbe()
    XCTAssertEqual(try read(input, count: 128 * 1024), server.body.prefix(128 * 1024))
    XCTAssertEqual(input.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(probe.read(1), .failure(.unsupported))
    XCTAssertEqual(try read(input, count: 4096), server.body.prefix(4096))
    bootstrap.finishInitialization()
    probe.cancel()
    await probe.join()
    input.cancel()
    await input.join()
  }

  func testUnverifiedDurationWaitsForConsistentPrimaryResponse() async throws {
    for cached in [false, true] {
      let server = try HTTPFixtureServer(.noValidator, size: 2 * 1024 * 1024)
      defer { server.stop() }
      let prepared = try PreparedSource(
        .http(HTTPRequest(url: server.url, kind: .recording)),
        buffering: cached
          ? .init(
            buffers: .init(
              pastBufferBytes: 1024 * 1024, futureBufferBytes: 65536)) : nil)
      let primary = try await prepared.open(purpose: .prepare)
      var measured = KirinoRecordingTimeInfo()
      measured.source.value = primary.sourceID.value
      measured.duration = .init(value: 20, timescale: 1, epoch: 0, valid: true)
      measured.confidence = KIRINO_DURATION_ESTIMATED
      measured.basis = KIRINO_TIME_BOUNDED_ENDPOINTS
      XCTAssertNotNil(prepared.capabilities(for: primary, time: measured).recordingTime?.duration)
      primary.driver.cancel()
      await primary.driver.join()
      let reopened = try await prepared.open(purpose: .recordingSeek, seek: .byteOffset(1024))
      XCTAssertEqual(reopened.identityEvidence.confidence, .uncertain)
      XCTAssertNil(prepared.capabilities(for: reopened).recordingTime?.duration)
      var current = KirinoRecordingTimeInfo()
      current.source.value = reopened.sourceID.value
      current.reason = KIRINO_TIME_INCOMPLETE
      XCTAssertNil(prepared.capabilities(for: reopened, time: current).recordingTime?.duration)
      XCTAssertEqual(reopened.driver.seek(1024, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
      XCTAssertEqual(
        try read(reopened.driver, count: 188, offset: 1024), server.body.subdata(in: 1024..<1212))
      XCTAssertEqual(
        prepared.capabilities(for: reopened, time: current).recordingTime?.duration?.value, 20)
      current.reason = KIRINO_TIME_SOURCE_CHANGED
      XCTAssertNil(prepared.capabilities(for: reopened, time: current).recordingTime?.duration)
      reopened.driver.cancel()
      await reopened.driver.join()
      await prepared.shutdown()
    }
  }

  func testUnverifiedInputBorrowsHeadWithoutChangingIdentityOrDisturbingPrimary() async throws {
    let server = try HTTPFixtureServer(.noValidator)
    defer { server.stop() }
    let prepared = try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording)))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    XCTAssertEqual(primary.identityEvidence.confidence, .uncertain)
    XCTAssertEqual(probe.identityEvidence.confidence, .uncertain)
    XCTAssertEqual(try read(probe.driver, count: 128 * 1024), server.body.prefix(128 * 1024))
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 128 * 1024), server.body.prefix(128 * 1024))
    XCTAssertEqual(server.requests.count, 1)
    primary.driver.cancel()
    await primary.driver.join()
  }
}
