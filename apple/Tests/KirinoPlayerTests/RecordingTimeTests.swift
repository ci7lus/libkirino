// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingTimeTests: XCTestCase, @unchecked Sendable {
  private let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
  private func check(
    _ source: PlaybackSource, confidence: RecordingTimeInformation.Confidence,
    reason: RecordingTimeInformation.Reason? = nil,
    identity: InputIdentityEvidence.Confidence? = nil, expectedSeconds: Double? = nil
  ) async throws {
    let worker = MediaWorker()
    let received = expectation(description: "recording time catalog")
    let consumer = Task {
      for await event in worker.events {
        worker.events.acknowledgeUnstaged(event)
        switch event {
        case .catalog(let catalog, _):
          if let identity {
            XCTAssertEqual(catalog.capabilities.identityEvidence.confidence, identity)
          }
          let value = try XCTUnwrap(catalog.capabilities.recordingTime)
          XCTAssertEqual(value.sourceID, catalog.sourceID)
          if let expectedSeconds {
            let duration = try XCTUnwrap(value.duration)
            XCTAssertEqual(
              Double(duration.value) / Double(duration.timescale), expectedSeconds,
              accuracy: 0.1)
          }
          XCTAssertEqual(
            value.confidence, confidence,
            "reason=\(value.reason) bytes=\(value.readBytes) reads=\(value.readCount) elapsed=\(value.elapsedMilliseconds)"
          )
          if let reason { XCTAssertEqual(value.reason, reason) }
          XCTAssertLessThanOrEqual(value.readBytes, UInt64(KIRINO_RECORDING_PROBE_BYTES))
          XCTAssertLessThanOrEqual(value.readCount, UInt64(KIRINO_RECORDING_PROBE_READS))
          if confidence == .unknown {
            XCTAssertNil(value.duration)
            XCTAssertNil(catalog.capabilities.knownTimeRange)
          } else {
            XCTAssertNotNil(value.duration)
            XCTAssertNotNil(catalog.capabilities.knownTimeRange)
          }
          received.fulfill()
          return
        case .failed(let failure, _, _, _):
          XCTFail("worker failed: \(failure)")
          received.fulfill()
          return
        default: break
        }
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(source)), purpose: .prepare,
      service: .ts(serviceID: 1), generation: 1)
    await fulfillment(of: [received], timeout: 10)
    worker.cancel()
    await worker.join()
    consumer.cancel()
    try await consumer.value
  }
  func testFiniteFileCompleteAndDiscontinuousEvidence() async throws {
    try await check(
      .file(root.appendingPathComponent(".local/acceptance/steady.ts")),
      confidence: .confirmed)
    try await check(
      .file(root.appendingPathComponent(".local/acceptance/pts_backward.ts")),
      confidence: .unknown, reason: .discontinuity)
  }
  func testValidatedHTTPRangeEndpointsAreEstimated() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    try await check(
      .http(HTTPRequest(url: server.url, kind: .recording)), confidence: .estimated)
    XCTAssertTrue(
      server.requests.contains { $0.lowercased().contains("if-range: \"fixture-v1\"") })
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=0-\r\n"))
    XCTAssertTrue(
      server.requests[1].lowercased().contains(
        "range: bytes=\(data.count - 1024 * 1024)-\(data.count - 1)\r\n"))
  }

  private func independentTime(_ driver: any InputDriver, bytes: UInt64 = 0) throws
    -> KirinoRecordingTimeInfo
  {
    let native = try NativeInput(driver)
    var source = native.source
    var config = KirinoRecordingProbeConfig()
    config.source_consistency_checked = true
    config.service_id = 1
    config.max_bytes = bytes
    var result = KirinoRecordingTimeInfo()
    _ = kirino_recording_time_probe(&source, &config, &result)
    return result
  }

  private func sparseTailRecording() throws -> Data {
    var data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    var null = Data(repeating: 0xff, count: 188)
    null.replaceSubrange(0..<4, with: [0x47, 0x1f, 0xff, 0x10])
    func pid(_ offset: Int) -> Int { (Int(data[offset + 1] & 31) << 8) | Int(data[offset + 2]) }
    let pat = try XCTUnwrap(stride(from: 0, to: data.count - 188, by: 188).first { pid($0) == 0 })
    let pmt = try XCTUnwrap(
      stride(from: 0, to: data.count - 188, by: 188).first { pid($0) == 0x1000 })
    let tables = data.subdata(in: pat..<(pat + 188)) + data.subdata(in: pmt..<(pmt + 188))
    let tail = ((data.count - 512 * 1024) / 188) * 188
    for at in stride(from: tail, to: data.count - 188, by: 188) {
      if pid(at) == 0 || pid(at) == 0x1000 { data.replaceSubrange(at..<(at + 188), with: null) }
    }
    var padding = Data()
    for _ in 0..<(16 * 1024 * 1024 / 188 + 1) { padding.append(null) }
    data.replaceSubrange(tail..<tail, with: padding)
    let at = ((data.count - 3 * 1024 * 1024) / 188) * 188
    data.replaceSubrange(at..<(at + tables.count), with: tables)
    return data
  }

  func testAdaptiveHTTPDurationPreservesPlaybackHeadAndEvidence() async throws {
    let data = try sparseTailRecording()
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    let probe = try await prepared.openDurationProbe(for: primary)
    defer {
      primary.driver.cancel()
      probe.driver.cancel()
    }
    let time = try independentTime(probe.driver)
    XCTAssertEqual(time.confidence, KIRINO_DURATION_ESTIMATED)
    XCTAssertEqual(
      Double(time.duration.value) / Double(time.duration.timescale), 20.032, accuracy: 0.1)
    XCTAssertLessThanOrEqual(time.read_bytes, UInt64(KIRINO_RECORDING_PROBE_BYTES))
    XCTAssertEqual(server.requests.count, 4)
    var previous = 0
    for (request, width) in zip(server.requests.dropFirst(), [1, 2, 4].map({ $0 * 1024 * 1024 })) {
      XCTAssertTrue(
        request.lowercased().contains(
          "range: bytes=\(data.count - width)-\(data.count - previous - 1)\r\n"))
      previous = width
    }
    probe.driver.cancel()
    await probe.driver.join()
    switch primary.driver.read(4096) {
    case .bytes(let bytes, let offset):
      XCTAssertEqual(offset, 0)
      XCTAssertEqual(bytes, data.prefix(bytes.count))
    default: XCTFail("probe disturbed primary prefix")
    }
    primary.driver.cancel()
    await primary.driver.join()
  }

  func testAdaptiveProbeFailureDoesNotBreakPrimaryPlayback() async throws {
    let data = try sparseTailRecording()
    for mode in [HTTPFixtureServer.Mode.range, .rangeTruncated, .reopenChanged] {
      let server = try HTTPFixtureServer(.range, body: data, responseModes: [3: mode])
      defer { server.stop() }
      let prepared = try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
      let primary = try await prepared.open(purpose: .prepare)
      let probe = try await prepared.openDurationProbe(for: primary)
      defer {
        primary.driver.cancel()
        probe.driver.cancel()
      }
      let time = try independentTime(probe.driver, bytes: mode == .range ? 3 * 1024 * 1024 : 0)
      XCTAssertEqual(time.confidence, KIRINO_DURATION_UNKNOWN)
      XCTAssertFalse(time.duration.valid)
      XCTAssertEqual(
        time.reason,
        mode == .range
          ? KIRINO_TIME_BYTE_LIMIT
          : mode == .reopenChanged ? KIRINO_TIME_SOURCE_CHANGED : KIRINO_TIME_IO_FAILURE,
        "mode=\(mode), bytes=\(time.read_bytes), reads=\(time.read_count), "
          + "elapsed=\(time.elapsed_milliseconds)ms, requests=\(server.requests.count), "
          + "sent=\(server.bodyBytesSentByRequest)")
      probe.driver.cancel()
      await probe.driver.join()
      switch primary.driver.read(4096) {
      case .bytes(let bytes, let offset):
        XCTAssertEqual(offset, 0)
        XCTAssertEqual(bytes, data.prefix(bytes.count))
      default: XCTFail("optional failure cancelled primary")
      }
      primary.driver.cancel()
      await primary.driver.join()
    }
  }

  func testAdaptiveExpansionSourceChangeFailsPreparation() async throws {
    let server = try HTTPFixtureServer(
      .range, body: sparseTailRecording(),
      responseModes: [3: .reopenChanged])
    defer { server.stop() }
    try await checkProbeSourceChange(server, expectedRequests: 3)
  }
  func testHTTPWithoutValidatorMeasuresEndpointsWithoutClaimingVerifiedIdentity() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(.noValidator, body: data)
    defer { server.stop() }
    try await check(
      .http(HTTPRequest(url: server.url, kind: .recording)), confidence: .estimated,
      identity: .uncertain, expectedSeconds: 20)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].lowercased().contains("range: bytes=0-\r\n"))
    XCTAssertTrue(server.requests.allSatisfy { !$0.lowercased().contains("if-range:") })
  }

  func testHTTPWithoutValidatorRejectsRegressingEndpointClock() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    var replacement = data
    replacement.replaceSubrange(
      (data.count - 256 * 1024)..<data.count, with: data.prefix(256 * 1024))
    let server = try HTTPFixtureServer(.noValidator, body: data, reconnectBody: replacement)
    defer { server.stop() }
    try await check(
      .http(HTTPRequest(url: server.url, kind: .recording)), confidence: .unknown,
      reason: .discontinuity, identity: .uncertain)
    XCTAssertEqual(server.requests.count, 2)
  }

  func testHTTPDurationFindsMediaAfterLongNullPacketPrefix() async throws {
    var nullPacket = Data(repeating: 0xff, count: 188)
    nullPacket.replaceSubrange(0..<4, with: [0x47, 0x1f, 0xff, 0x10])
    var data = Data()
    for _ in 0..<1700 { data.append(nullPacket) }
    data.append(
      try Data(contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts")))
    let file = FileManager.default.temporaryDirectory
      .appendingPathComponent("kirino-duration-\(UUID().uuidString).ts")
    try data.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    func probe(_ input: any InputDriver) throws -> RecordingTimeInformation {
      let native = try NativeInput(input)
      var source = native.source
      var config = KirinoRecordingProbeConfig()
      config.source_consistency_checked = true
      var result = KirinoRecordingTimeInfo()
      _ = kirino_recording_time_probe(&source, &config, &result)
      return RecordingTimeInformation(result)
    }
    let local = FileInput(url: file)
    _ = try await local.open()
    defer { local.cancel() }
    let expected = try probe(local)
    XCTAssertEqual(expected.confidence, .estimated)
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    let independent = try await prepared.open(purpose: .durationProbe)
    let actual = try probe(independent.driver)
    independent.driver.cancel()
    await independent.driver.join()
    XCTAssertEqual(
      actual.confidence, .estimated,
      "reason=\(actual.reason) bytes=\(actual.readBytes) reads=\(actual.readCount)")
    XCTAssertEqual(actual.duration, expected.duration)
    XCTAssertLessThanOrEqual(actual.readBytes, UInt64(KIRINO_RECORDING_PROBE_BYTES))
    XCTAssertLessThanOrEqual(actual.readCount, UInt64(KIRINO_RECORDING_PROBE_READS))
  }
  func testSmallHTTPRecordingIsConfirmedUsingOnlyPrimaryHead() async throws {
    let data = try Data(contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts"))
    XCTAssertGreaterThan(data.count, 512 * 1024)
    XCTAssertLessThan(data.count, 1024 * 1024)
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    try await check(.http(HTTPRequest(url: server.url, kind: .recording)), confidence: .confirmed)
    XCTAssertEqual(server.requests.count, 1)
  }
  func testHTTPPrepareWithDenseByteSeekFixturePreservesProbe() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/byte-seek-vbr.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    try await check(.http(HTTPRequest(url: server.url, kind: .recording)), confidence: .estimated)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertEqual(
      server.requests.filter { $0.lowercased().contains("range: bytes=0-\r\n") }.count, 1)
  }
  private actor HeaderCalls {
    var count = 0
    func next() -> Int {
      count += 1
      return count
    }
  }
  func testDurationReadDeadlineCancelsPartiallyFilledHTTPBuffer() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(.rangeDelayed, body: data)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    let independent = try await prepared.open(purpose: .durationProbe)
    let native = try NativeInput(independent.driver)
    var source = native.source
    var config = KirinoRecordingProbeConfig()
    config.source_consistency_checked = true
    config.max_milliseconds = 100
    var result = KirinoRecordingTimeInfo()
    let started = ContinuousClock.now
    _ = kirino_recording_time_probe(&source, &config, &result)
    independent.driver.cancel()
    await independent.driver.join()
    XCTAssertEqual(RecordingTimeInformation(result).reason, .deadline)
    XCTAssertLessThan(started.duration(to: .now), .seconds(1))
  }
  func testDurationTailOpenDeadlineAndStopCancelBothReaders() async throws {
    for cancel in [false, true] {
      let data = try Data(
        contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
      let server = try HTTPFixtureServer(.range, body: data)
      defer { server.stop() }
      let calls = HeaderCalls()
      let entering = expectation(description: "bounded tail opening")
      let catalog =
        cancel ? nil : expectation(description: "prepare continues with unknown duration")
      let request = HTTPRequest(
        url: server.url, kind: .recording,
        headers: {
          if await calls.next() == 2 {
            entering.fulfill()
            try await Task.sleep(for: .seconds(10))
          }
          return [:]
        })
      let worker = MediaWorker(limits: .init(maxPrepareMilliseconds: 1000))
      let consumer = Task {
        for await event in worker.events {
          worker.events.acknowledgeUnstaged(event)
          if case .catalog(let value, _) = event {
            XCTAssertEqual(value.capabilities.recordingTime?.confidence, .unknown)
            XCTAssertEqual(value.capabilities.recordingTime?.reason, .deadline)
            catalog?.fulfill()
            return
          }
        }
      }
      worker.start(
        source: try PreparedSource(PlaybackSourceContext(.http(request))), purpose: .prepare,
        service: .ts(serviceID: 1), generation: 1)
      await fulfillment(of: [entering], timeout: 2)
      let started = ContinuousClock.now
      if let catalog { await fulfillment(of: [catalog], timeout: 2) }
      worker.cancel()
      await worker.join()
      consumer.cancel()
      await consumer.value
      XCTAssertLessThan(started.duration(to: .now), cancel ? .milliseconds(400) : .seconds(2))
      if cancel { XCTAssertEqual(server.requests.count, 1) }
    }
  }
  private func checkProbeSourceChange(_ server: HTTPFixtureServer, expectedRequests: Int = 2)
    async throws
  {
    let worker = MediaWorker()
    let failed = expectation(description: "validated probe source changed")
    let consumer = Task {
      for await event in worker.events {
        worker.events.acknowledgeUnstaged(event)
        if case .failed(let failure, _, _, _) = event {
          XCTAssertEqual(failure, .sourceChanged)
          failed.fulfill()
          return
        }
        if case .catalog = event {
          XCTFail("changed recording prepared")
          failed.fulfill()
          return
        }
      }
    }
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording)))),
      purpose: .prepare, service: .ts(serviceID: 1), generation: 1)
    await fulfillment(of: [failed], timeout: 2)
    worker.cancel()
    await worker.join()
    consumer.cancel()
    await consumer.value
    XCTAssertEqual(server.requests.count, expectedRequests)
  }
  func testProbeSourceChangeFailsPreparation() async throws {
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let changedValidator = try HTTPFixtureServer(.reopenChanged, body: data)
    defer { changedValidator.stop() }
    try await checkProbeSourceChange(changedValidator)
    let changedLength = try HTTPFixtureServer(
      .noValidator, body: data,
      reconnectBody: data + Data(repeating: 0, count: 188))
    defer { changedLength.stop() }
    try await checkProbeSourceChange(changedLength)
    let target = try HTTPFixtureServer(.noValidator, body: data)
    defer { target.stop() }
    let changedURL = try HTTPFixtureServer(.reopenRedirect, redirect: target.url, body: data)
    defer { changedURL.stop() }
    try await checkProbeSourceChange(changedURL)
  }

  func testUnknownTimeIsOwnedAndDoesNotCreateSeekRange() throws {
    var value = KirinoRecordingTimeInfo()
    value.source.value = 42
    value.revision = 7
    value.reason = KIRINO_TIME_NO_TIMESTAMPS
    value.media_timeline_discontinuous = true
    let copy = RecordingTimeInformation(value)
    value.source.value = 99
    XCTAssertEqual(copy.sourceID.value, 42)
    XCTAssertNil(copy.duration)
    XCTAssertNil(copy.knownSeekRange)
    XCTAssertEqual(copy.reason, .noTimestamps)
    XCTAssertTrue(copy.mediaTimelineDiscontinuous)
  }
}
