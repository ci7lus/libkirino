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

  private func boundedRanges(_ requests: [String]) throws -> [Range<Int>] {
    try requests.dropFirst().map { request in
      let line = try XCTUnwrap(
        request.components(separatedBy: "\r\n").first {
          $0.lowercased().hasPrefix("range:")
        })
      let bounds = try XCTUnwrap(line.components(separatedBy: "=").last).split(separator: "-")
      return try XCTUnwrap(Int(bounds[0]))..<(XCTUnwrap(Int(bounds[1])) + 1)
    }
  }

  func testShortSegmentsFillOneMiBSuffixAndOnlyFetchExpansionGap() async throws {
    let unit = 1024 * 1024
    let segment = 128 * 1024
    let server = try HTTPFixtureServer(.range, size: 4 * unit, maximumRangeBytes: segment)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    let probe = try await prepared.openDurationProbe(for: primary)
    defer { probe.driver.cancel() }
    XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: unit, offset: UInt64(3 * unit)), server.body.suffix(unit))
    XCTAssertEqual(probe.driver.read(1), .end)
    let firstRequests = server.requests
    XCTAssertTrue(
      firstRequests[1].lowercased().contains("range: bytes=\(3 * unit)-\(4 * unit - 1)\r\n"))
    XCTAssertEqual(firstRequests.count, 9)
    XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit)),
      server.body.suffix(2 * unit))
    XCTAssertEqual(probe.driver.read(1), .end)
    XCTAssertEqual(server.requests.count, 17)
    let ranges = try boundedRanges(server.requests)
    let expectedStarts =
      Array(stride(from: 3 * unit, to: 4 * unit, by: segment))
      + Array(stride(from: 2 * unit, to: 3 * unit, by: segment))
    XCTAssertEqual(ranges.map(\.lowerBound), expectedStarts)
    XCTAssertEqual(Array(ranges.prefix(8)).map(\.upperBound), Array(repeating: 4 * unit, count: 8))
    XCTAssertEqual(Array(ranges.suffix(8)).map(\.upperBound), Array(repeating: 3 * unit, count: 8))
    let sent = server.bodyBytesSentByRequest.filter { $0.key > 1 }.values.reduce(0, +)
    XCTAssertEqual(sent, 2 * unit)
    let requestCount = server.requests.count
    XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit)),
      server.body.suffix(2 * unit))
    XCTAssertEqual(server.requests.count, requestCount)
    probe.driver.cancel()
    await probe.driver.join()
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testAdaptiveSuffixFetchesOnlyMissingIntervals() async throws {
    let unit = 1024 * 1024
    let server = try HTTPFixtureServer(.range, size: 20 * unit)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    defer {
      probe.driver.cancel()
      primary.driver.cancel()
    }
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    var previous = 0
    var expected: [Range<Int>] = []
    for width in [1, 2, 4, 8, 16].map({ $0 * unit }) {
      let start = server.body.count - width
      let seek = probe.driver.seek(-Int64(width), whence: KIRINO_SEEK_END)
      guard seek.status == KIRINO_OK else {
        return XCTFail("suffix expansion refused: \(seek.status)")
      }
      XCTAssertEqual(
        try read(probe.driver, count: width, offset: UInt64(start)), server.body.suffix(width))
      expected.append(start..<(server.body.count - previous))
      previous = width
    }
    XCTAssertEqual(try boundedRanges(server.requests), expected)
    XCTAssertEqual(expected.reduce(0) { $0 + $1.count }, 16 * unit)
    for (index, range) in expected.enumerated() {
      XCTAssertFalse(expected.prefix(index).contains { $0.overlaps(range) })
    }
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 65536), server.body.prefix(65536))
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testGapResponseEndContinuesIntoRetainedSuffix() async throws {
    let unit = 1024 * 1024
    let server = try HTTPFixtureServer(.range, size: 4 * unit)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    defer {
      probe.driver.cancel()
      primary.driver.cancel()
    }
    XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: unit, offset: UInt64(3 * unit)), server.body.suffix(unit))
    let expanded = probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END)
    guard expanded.status == KIRINO_OK else { return XCTFail("gap expansion refused") }
    XCTAssertEqual(
      try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit)),
      server.body.suffix(2 * unit))
    XCTAssertEqual(probe.driver.read(1), .end)
    let requests = server.requests.count
    for _ in 0..<2 {
      XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      XCTAssertEqual(
        try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit)),
        server.body.suffix(2 * unit))
    }
    XCTAssertEqual(server.requests.count, requests)
    XCTAssertEqual(try boundedRanges(server.requests), [3 * unit..<4 * unit, 2 * unit..<3 * unit])
    probe.driver.cancel()
    await probe.driver.join()
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testExpansionDrainsPartialSuffixWithoutRefetch() async throws {
    let unit = 1024 * 1024
    let server = try HTTPFixtureServer(.range, size: 4 * unit)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    defer {
      probe.driver.cancel()
      primary.driver.cancel()
    }
    XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 4096, offset: UInt64(3 * unit)),
      server.body.subdata(in: 3 * unit..<(3 * unit + 4096)))
    XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit)),
      server.body.suffix(2 * unit))
    XCTAssertEqual(try boundedRanges(server.requests), [3 * unit..<4 * unit, 2 * unit..<3 * unit])
    probe.driver.cancel()
    await probe.driver.join()
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testExpansionSourceChangeInvalidatesResult() async throws {
    for mode in [
      HTTPFixtureServer.Mode.reopenChanged, .wrongRange, .rangeTruncated, .overlongRange,
    ] {
      let unit = 1024 * 1024
      let server = try HTTPFixtureServer(.range, size: 4 * unit, responseModes: [3: mode])
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
      let primary = try await prepared.open(purpose: .prepare)
      let probe = try await prepared.openDurationProbe(for: primary)
      defer {
        probe.driver.cancel()
        primary.driver.cancel()
      }
      XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
      XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      XCTAssertEqual(
        try read(probe.driver, count: unit, offset: UInt64(3 * unit)), server.body.suffix(unit))
      XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      do {
        _ = try read(probe.driver, count: 2 * unit, offset: UInt64(2 * unit))
        XCTFail("invalid expansion was accepted")
      } catch {
        XCTAssertEqual(error as? InputFailure, mode == .reopenChanged ? .sourceChanged : .ioError)
      }
      XCTAssertNotEqual(
        probe.driver.seek(-Int64(4 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      XCTAssertEqual(server.requests.count, 3)
      probe.driver.cancel()
      await probe.driver.join()
      XCTAssertEqual(try read(primary.driver, count: 65536), server.body.prefix(65536))
      primary.driver.cancel()
      await primary.driver.join()
    }
  }

  func testOverlongPartialSuffixFailsBeforeExpansion() async throws {
    let unit = 1024 * 1024
    let server = try HTTPFixtureServer(.range, size: 4 * unit, responseModes: [2: .overlongRange])
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    defer {
      primary.driver.cancel()
      probe.driver.cancel()
    }
    XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(
      try read(probe.driver, count: 4096, offset: UInt64(3 * unit)),
      server.body.subdata(in: 3 * unit..<(3 * unit + 4096)))
    XCTAssertEqual(
      probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_IO_ERROR)
    XCTAssertEqual(server.requests.count, 2)
    probe.driver.cancel()
    await probe.driver.join()
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testCancelledExpansionWakesBlockedRead() async throws {
    let unit = 1024 * 1024
    for mode in [HTTPFixtureServer.Mode.rangeDelayed, .rangeOpenDelayed] {
      let server = try HTTPFixtureServer(
        .range, size: 4 * unit,
        responseModes: [3: mode])
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
      let primary = try await prepared.open(purpose: .prepare)
      let probe = try await prepared.openDurationProbe(for: primary)
      defer {
        probe.driver.cancel()
        primary.driver.cancel()
      }
      XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
      XCTAssertEqual(probe.driver.seek(-Int64(unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      XCTAssertEqual(
        try read(probe.driver, count: unit, offset: UInt64(3 * unit)), server.body.suffix(unit))
      XCTAssertEqual(probe.driver.seek(-Int64(2 * unit), whence: KIRINO_SEEK_END).status, KIRINO_OK)
      let reading = Task.detached { probe.driver.read(65536) }
      let deadline = ContinuousClock.now + .seconds(2)
      while server.requests.count < 3, ContinuousClock.now < deadline { await Task.yield() }
      XCTAssertEqual(server.requests.count, 3)
      probe.driver.cancel()
      inputAssertEqual(await reading.value, .failure(.cancelled))
      await probe.driver.join()
      XCTAssertEqual(try read(primary.driver, count: 65536), server.body.prefix(65536))
      primary.driver.cancel()
      await primary.driver.join()
    }
  }

  func testHeadTailOverlapUsesRetainedHead() async throws {
    for cached in [false, true] {
      for mode in [HTTPFixtureServer.Mode.range, .noValidator] {
        let server = try HTTPFixtureServer(mode, size: 1_200_000)
        defer { server.stop() }
        let prepared = try PreparedSource(
          PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
          buffering: cached
            ? .init(buffers: .init(pastBufferBytes: 1024 * 1024, futureBufferBytes: 65536)) : nil)
        let primary = try await prepared.open(purpose: .prepare)
        let probe = try await prepared.openDurationProbe(for: primary)
        defer {
          probe.driver.cancel()
          primary.driver.cancel()
        }
        let head = 256 * 1024
        XCTAssertEqual(try read(probe.driver, count: head), server.body.prefix(head))
        let start = server.body.count - 1024 * 1024
        XCTAssertEqual(
          probe.driver.seek(-Int64(1024 * 1024), whence: KIRINO_SEEK_END).status, KIRINO_OK)
        XCTAssertEqual(
          try read(probe.driver, count: 1024 * 1024, offset: UInt64(start)),
          server.body.suffix(1024 * 1024))
        for _ in 0..<2 {
          XCTAssertEqual(
            probe.driver.seek(-Int64(server.body.count), whence: KIRINO_SEEK_END).status, KIRINO_OK)
          XCTAssertEqual(try read(probe.driver, count: server.body.count), server.body)
        }
        XCTAssertEqual(try boundedRanges(server.requests), [head..<server.body.count])
        probe.driver.cancel()
        await probe.driver.join()
        XCTAssertEqual(try read(primary.driver, count: head), server.body.prefix(head))
        primary.driver.cancel()
        await primary.driver.join()
      }
    }
  }

  func testProbeHeadReplayPreservesPrimaryBytesWithAndWithoutCache() async throws {
    for cached in [false, true] {
      let server = try HTTPFixtureServer(.range, size: 2 * 1024 * 1024)
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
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
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))), capacity: 4096)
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
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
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
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(
      probe.driver.seek(-Int64(server.body.count), whence: KIRINO_SEEK_END).status, KIRINO_OK)
    XCTAssertEqual(try read(probe.driver, count: server.body.count), server.body)
    XCTAssertEqual(probe.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(probe.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(try read(probe.driver, count: 65536), server.body.prefix(65536))
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(
      server.requests[1].lowercased().contains("range: bytes=65536-\(server.body.count - 1)\r\n"))
    probe.driver.cancel()
    await probe.driver.join()
    XCTAssertEqual(try read(primary.driver, count: 65536), server.body.prefix(65536))
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testSmallResourceHeadIncludesBytesAfter512KiBWithoutTail() async throws {
    let server = try HTTPFixtureServer(.range, size: 800000)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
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
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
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
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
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
