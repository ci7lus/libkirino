import Foundation
import KirinoAppleBridge
// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class ByteSeekTests: XCTestCase {
  func testUncachedHTTPByteSeekStartsOneTargetStream() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    for (mode, pastBytes, packetSize) in [
      (HTTPFixtureServer.Mode.range, 0, 188), (.range, 188 * 64, 188),
      (.noValidator, 0, 188), (.noValidator, 188 * 64, 188),
      (.range, 0, 192), (.range, 188 * 64, 204),
    ] {
      var wrapped = Data()
      if packetSize != 188 {
        for offset in stride(from: 0, to: data.count, by: 188) {
          if packetSize == 192 { wrapped.append(Data(repeating: 0, count: 4)) }
          wrapped.append(data.subdata(in: offset..<(offset + 188)))
          if packetSize == 204 { wrapped.append(Data(repeating: 0, count: 16)) }
        }
      }
      let server = try HTTPFixtureServer(mode, body: packetSize == 188 ? data : wrapped)
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let output = await AppleOutput(backend: backend)
      let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
      addTeardownBlock {
        await session.stop()
        server.stop()
      }
      let catalog = try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
        buffering: .init(pastBufferBytes: pastBytes, futureBufferBytes: 65536))
      let measured = try XCTUnwrap(catalog.capabilities.recordingTime?.duration)
      if mode == .noValidator {
        XCTAssertEqual(catalog.capabilities.identityEvidence.confidence, .uncertain)
      }
      for fraction in [0.8, 0] {
        let before = server.requests.count
        let result = try await session.seek(toByteFraction: fraction)
        let begin =
          result.requestedOffset > 4 * 1024 * 1024
          ? result.requestedOffset - 4 * 1024 * 1024 : 0
        let ranges = server.requests.dropFirst(before).compactMap { request in
          request.components(separatedBy: "\r\n").first { $0.lowercased().hasPrefix("range:") }?
            .lowercased()
        }
        XCTAssertEqual(
          ranges, ["range: bytes=\(begin)-"], "pastBytes=\(pastBytes), packetSize=\(packetSize)")
        XCTAssertGreaterThanOrEqual(
          try XCTUnwrap(result.actual.bytePosition?.offset), result.requestedOffset)
        XCTAssertEqual(result.actual.recordingTime?.duration, measured)
      }
      await session.stop()
      server.stop()
    }
  }
  func testDirectHTTPSeekRejectsChangedTargetBeforeReady() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    for (pastBytes, elapsed) in [
      (0, Optional<Int>.none), (188 * 64, nil), (0, 12), (188 * 64, 12), (0, 0),
    ] {
      let server = try HTTPFixtureServer(.reopenChanged, body: data)
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let output = await AppleOutput(backend: backend)
      let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
      addTeardownBlock {
        await session.stop()
        server.stop()
      }
      let calls = HeaderCalls()
      let request = HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          if await calls.next() == 2 { throw InputFailure.unsupported }
          return [:]
        })
      _ = try await session.prepare(
        PlaybackSourceContext(.http(request)),
        buffering: .init(pastBufferBytes: pastBytes, futureBufferBytes: 65536))
      let before = server.requests.count
      do {
        if let elapsed {
          _ = try await session.seek(
            toElapsed: .init(value: Int64(elapsed), timescale: 1), mode: .exact)
        } else {
          _ = try await session.seek(toByteFraction: 0.8)
        }
        XCTFail("changed target accepted")
      } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .sourceChanged) }
      XCTAssertEqual(server.requests.count, before + 1)
      await session.stop()
      server.stop()
    }
  }
  func testByteAndExactEndSeeksValidateFreshResponse() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let redirect = try HTTPFixtureServer(.noValidator, body: data)
    defer { redirect.stop() }
    for mode in [
      HTTPFixtureServer.Mode.range, .reopenChanged, .reopenLength, .noValidator, .reopenRedirect,
    ] {
      for pastBytes in [0, 188 * 64] {
        for fraction in [0.8, 1.0] {
          let server = try HTTPFixtureServer(
            mode, redirect: redirect.url, body: data,
            reconnectBody: mode == .noValidator ? data + Data(repeating: 0, count: 188) : nil)
          let backend = await FakeOutput()
          await OutputActor.run { backend.autoComplete = true }
          let session = await PlaybackSession(
            output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
          let calls = HeaderCalls()
          let request = HTTPRequest(
            url: server.url, kind: .recording,
            headers: {
              if await calls.next() == 2 { throw InputFailure.unsupported }
              return [:]
            })
          _ = try await session.prepare(
            PlaybackSourceContext(.http(request)),
            buffering: .init(pastBufferBytes: pastBytes, futureBufferBytes: 65536))
          let before = server.requests.count
          do {
            let result = try await session.seek(toByteFraction: fraction)
            XCTAssertEqual(mode, .range)
            XCTAssertEqual(result.actual.state, fraction == 1 ? .ended : .paused)
          } catch {
            XCTAssertNotEqual(mode, .range)
            XCTAssertTrue(
              (error as? InputFailure) == .sourceChanged
                || (error as? PlaybackFailure) == .sourceChanged)
          }
          XCTAssertEqual(server.requests.count, before + 1)
          await session.stop()
          server.stop()
        }
      }
    }
  }

  func testHTTPByteSeekWaitsWithinConnectionTimeout() async throws {
    try await checkHTTPByteSeekDelay(timeout: 5000, delay: .milliseconds(750), completes: true)
  }

  func testHTTPByteSeekStillExpiresConnectionTimeout() async throws {
    try await checkHTTPByteSeekDelay(timeout: 2000, delay: .milliseconds(2500), completes: false)
  }

  private func checkHTTPByteSeekDelay(timeout: UInt32, delay: Duration, completes: Bool)
    async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    let server = try HTTPFixtureServer(.range, body: data, initialBytes: 0)
    let limits = PlaybackLimits(maxPrepareMilliseconds: timeout, maxRecoveryMilliseconds: 200)
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(
      output: output, limits: limits,
      workerFactory: { MediaWorker(limits: limits) })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))),
      buffering: .init(pastBufferBytes: 0, futureBufferBytes: 65536))
    let before = server.requests.count
    server.setResponseMode(fromIndex: before + 1, .rangeDelayed)
    let requested = expectation(description: "uncached seek opens a range")
    requested.assertForOverFulfill = false
    server.onRequest = { requested.fulfill() }
    let seeking = Task { try await session.seek(toByteFraction: 0.8) }
    await fulfillment(of: [requested], timeout: 2)
    try await Task.sleep(for: delay)
    server.releaseDelayedBodies()
    do {
      let result = try await seeking.value
      XCTAssertTrue(completes)
      XCTAssertTrue(result.actual.mediaTime.valid)
      XCTAssertEqual(result.actual.state, .paused)
    } catch {
      XCTAssertFalse(completes)
      inputAssertEqual(error as? PlaybackFailure, .limit)
      inputAssertEqual(await session.state, .failed)
    }
    XCTAssertGreaterThan(server.requests.count, before)
    await session.stop()
  }

  func testUncachedHTTPTimeSeekReusesInitializationPrefix() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    for pastBytes in [0, 188 * 64] {
      let server = try HTTPFixtureServer(.range, body: data)
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let output = await AppleOutput(backend: backend)
      let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
      addTeardownBlock {
        await session.stop()
        server.stop()
      }
      _ = try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
        buffering: .init(pastBufferBytes: pastBytes, futureBufferBytes: 65536))
      let before = server.requests.count
      let result = try await session.seek(toElapsed: .init(value: 12, timescale: 1), mode: .exact)
      let ranges = server.requests.dropFirst(before).compactMap { request in
        request.components(separatedBy: "\r\n").first { $0.lowercased().hasPrefix("range:") }?
          .lowercased()
      }
      XCTAssertFalse(ranges.isEmpty)
      XCTAssertEqual(ranges.filter { $0 == "range: bytes=0-" }.count, 1, "\(ranges)")
      XCTAssertTrue(ranges.allSatisfy { $0.hasSuffix("-") }, "\(ranges)")
      XCTAssertGreaterThanOrEqual(try XCTUnwrap(result.actual.elapsed).cmTime.seconds, 11.9)
      await session.stop()
      server.stop()
    }
  }
  func testTimeSeekFinishesNativeInitializationBeforeOpeningNetwork() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    for target in [Optional<PlaybackTime>.none, .init(value: 12, timescale: 1)] {
      let before = server.requests.count
      let opened = try await prepared.open(
        purpose: target == nil ? .prepare : .recordingSeek,
        seek: target.map { .mediaTime($0) })
      let native = try NativeInput(opened.driver)
      var input = native.source
      var config = KirinoAppleWorkerConfig()
      let analysis = try NativeAnalysis(
        identity: opened.identity, transport: .ts, service: .automatic)
      config.demux.observer = analysis.handle
      if let target {
        config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
        config.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
        config.seek_target.media_time = KirinoTime(
          value: target.value,
          timescale: target.timescale, epoch: 0, valid: true)
      }
      var completed = false
      native.onInitializationComplete = {
        if target != nil { XCTAssertEqual(server.requests.count, before) }
        completed = true
        prepared.finishInitialization(for: opened)
      }
      config.initialization_context = Unmanaged.passUnretained(native).toOpaque()
      config.initialization_complete = { context in
        Unmanaged<NativeInput>.fromOpaque(context!).takeUnretainedValue()
          .onInitializationComplete?()
      }
      var worker: OpaquePointer?
      let status = openTestMediaWorker(&input, &config, &worker)
      XCTAssertEqual(status, KIRINO_OK)
      XCTAssertTrue(completed)
      if let worker { kirino_apple_worker_destroy(worker) }
      withExtendedLifetime(native) {}
      opened.driver.cancel()
      await opened.driver.join()
    }
    await prepared.shutdown()
  }
  func testFractionBoundsAndRounding() throws {
    XCTAssertEqual(try byteSeekOffset(fraction: 0, length: 1), 0)
    XCTAssertEqual(try byteSeekOffset(fraction: 1.nextDown, length: 1), 0)
    XCTAssertEqual(try byteSeekOffset(fraction: 0.5667777, length: 1_000_000), 566777)
    XCTAssertLessThan(
      try byteSeekOffset(fraction: 1.nextDown, length: UInt64(Int64.max)), UInt64(Int64.max))
    for f in [Double.nan, .infinity, -.infinity, -0.1, 1.1] {
      XCTAssertThrowsError(try byteSeekOffset(fraction: f, length: 100))
    }
    XCTAssertThrowsError(try byteSeekOffset(fraction: 0, length: 0))
  }
  func testWrappedMediaKeepsElapsedAndTimeSeekInSourceCoordinates() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/acceptance/wrap.ts"))))
    let result = try await session.seek(
      toElapsed: PlaybackTime(value: 1, timescale: 1), mode: .exact)
    let elapsed = try XCTUnwrap(result.actual.elapsed)
    XCTAssertGreaterThanOrEqual(elapsed.cmTime.seconds, 0.5)
    XCTAssertLessThan(elapsed.cmTime.seconds, 2)
    await session.stop()
  }

  private actor HeaderCalls {
    private var count = 0
    func next() -> Int {
      count += 1
      return count
    }
  }
  func testVBRFractionSeekWithUnknownDurationUsesRangeAndActualSample() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/byte-seek-vbr.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let calls = HeaderCalls()
    let request = HTTPRequest(
      url: server.url, kind: .recording,
      headers: {
        if await calls.next() == 2 { throw InputFailure.unsupported }
        return [:]
      })
    _ = try await session.prepare(PlaybackSourceContext(.http(request)))
    let prepared = await session.position()
    XCTAssertNil(prepared.recordingTime?.duration)
    XCTAssertEqual(prepared.recordingTime?.reason, .unsupportedInput)
    XCTAssertEqual(prepared.seekCapabilities.byteFraction, .available)
    let result = try await session.seek(toByteFraction: 0.5667777)
    XCTAssertNotNil(result.actual.elapsed)
    XCTAssertNil(result.actual.timeFraction)
    XCTAssertEqual(result.actual.recordingTime?.mediaTimelineDiscontinuous, false)
    XCTAssertEqual(result.actual.seekCapabilities.byteFraction, .available)
    XCTAssertEqual(result.requestedOffset, UInt64((0.5667777 * Double(data.count)).rounded(.down)))
    XCTAssertGreaterThanOrEqual(
      try XCTUnwrap(result.actual.bytePosition?.offset), result.requestedOffset)
    XCTAssertEqual(result.actual.state, .paused)
    XCTAssertTrue(server.requests.contains { $0.lowercased().contains("range: bytes=") })
    let before = await session.position()
    do {
      _ = try await session.seek(toByteFraction: .nan)
      XCTFail("NaN accepted")
    } catch {}
    let after = await session.position()
    XCTAssertEqual(before.epoch, after.epoch)
    let end = try await session.seek(toByteFraction: 1)
    XCTAssertEqual(end.actual.state, .ended)
    XCTAssertEqual(end.actual.bytePosition?.offset, UInt64(data.count))
    XCTAssertEqual(end.actual.bytePosition?.basis, .endOfInput)
    await session.stop()
  }

  func testByteSeekWithoutPrimarySampleEndsInsteadOfRetryingCorruption() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    var data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    var null = Data([0x47, 0x1f, 0xff, 0x10])
    null.append(Data(repeating: 0xff, count: 184))
    for _ in 0..<6000 { data.append(null) }
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let before = server.requests.count
    let start = ContinuousClock.now
    do {
      _ = try await session.seek(toByteFraction: 0.98)
      XCTFail("missing landing accepted")
    } catch {
      inputAssertEqual(error as? PlaybackFailure, .failed(code: Int32(KIRINO_END.rawValue)))
    }
    XCTAssertLessThan(start.duration(to: .now), .seconds(5))
    XCTAssertEqual(server.requests.count, before + 1)
    inputAssertEqual(await session.state, .failed)
    await session.stop()
  }

  /// The byte of the first audio PES whose PTS reaches `ticks`.
  private func audioByte(in data: Data, pid: UInt16, atTicks ticks: Int64) throws -> UInt64 {
    var offset = 0
    while offset + 188 <= data.count {
      let flags = data[offset + 3]
      let start = data[offset + 1] & 0x40 != 0
      let packetPID = (UInt16(data[offset + 1] & 0x1f) << 8) | UInt16(data[offset + 2])
      if packetPID == pid, start, flags & 0x10 != 0 {
        let payload = offset + 4 + (flags & 0x20 != 0 ? 1 + Int(data[offset + 4]) : 0)
        if data[payload] == 0, data[payload + 1] == 0, data[payload + 2] == 1,
          data[payload + 7] & 0x80 != 0
        {
          let b = (payload + 9..<payload + 14).map { Int64(data[$0]) }
          let pts = ((b[0] >> 1) & 7) << 30 | b[1] << 22 | (b[2] >> 1) << 15 | b[3] << 7 | b[4] >> 1
          if pts >= ticks { return UInt64(offset) }
        }
      }
      offset += 188
    }
    throw XCTSkip("no audio at the time")
  }
  private func assertStartFromKnownByte(
    fixture name: String, overFile: Bool = false, knownAfterTarget: Double = 0.5
  ) async throws {
    let url = try CommercialFixtures.transportStream(name)
    let data = try Data(contentsOf: url, options: .alwaysMapped)
    let server = try HTTPFixtureServer(.range, body: data)
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    let catalog = try await session.prepare(
      overFile
        ? PlaybackSourceContext(.file(url))
        : PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
      buffering: .init(pastBufferBytes: 0, futureBufferBytes: 65536))
    let origin = try XCTUnwrap(catalog.capabilities.recordingTime?.observedStart).cmTime.seconds
    let before = server.requests.count
    let enqueued = await OutputActor.run { backend.videoPTS.count }
    let elapsed = 100.25
    let target = origin + elapsed
    // A walk knows the byte of the end of a break, 0.5 s after its target.
    let known = try audioByte(
      in: data, pid: 257, atTicks: Int64((target + knownAfterTarget) * 90000))
    let result = try await session.seekCommercialLanding(
      toElapsed: .init(value: Int64(elapsed * 90000), timescale: 90000, epoch: 0),
      fromKnownByte: known, bytesPerSecond: Double(data.count) / 180)
    let pts = await OutputActor.run { Array(backend.videoPTS.dropFirst(enqueued)) }
    let first = try XCTUnwrap(pts.first).seconds
    XCTAssertGreaterThan(first + 1001.0 / 30000, target)
    XCTAssertLessThan(abs(first - target), 0.1, "first \(first), target \(target)")
    XCTAssertLessThan(abs(try XCTUnwrap(result.actual.elapsed).cmTime.seconds - elapsed), 0.1)
    let ranges = server.requests.dropFirst(before).filter { $0.lowercased().contains("range:") }
    XCTAssertEqual(ranges.count, overFile ? 0 : 1, "\(ranges)")
  }
  func testTSStartFromKnownByteLandsAtTheTime() async throws {
    try await assertStartFromKnownByte(fixture: "commercial-grid")
  }
  func testTSStartFromKnownByteLandsOnAFile() async throws {
    try await assertStartFromKnownByte(fixture: "commercial-grid", overFile: true)
  }
  /// Reading 4 MiB back and 1.5 s forward passes the recovery budget, so
  /// this needs the allowance.
  func testTSStartFromAnEarlyKnownByteUsesTheAllowance() async throws {
    try await assertStartFromKnownByte(fixture: "commercial-grid-30mbps", knownAfterTarget: -0.5)
  }
  func testTSStartFromKnownByteFitsAt30Mbps() async throws {
    try await assertStartFromKnownByte(fixture: "commercial-grid-30mbps")
  }
}
