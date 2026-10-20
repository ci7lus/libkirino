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
    reason: RecordingTimeInformation.Reason? = nil
  ) async throws {
    let worker = MediaWorker()
    let received = expectation(description: "recording time catalog")
    let consumer = Task {
      for await event in worker.events {
        worker.events.acknowledgeUnstaged(event)
        switch event {
        case .catalog(let catalog, _):
          let value = try XCTUnwrap(catalog.capabilities.recordingTime)
          XCTAssertEqual(value.sourceID, catalog.sourceID)
          XCTAssertEqual(
            value.confidence, confidence,
            "reason=\(value.reason) bytes=\(value.readBytes) reads=\(value.readCount) elapsed=\(value.elapsedMilliseconds)"
          )
          if let reason { XCTAssertEqual(value.reason, reason) }
          XCTAssertLessThanOrEqual(value.readBytes, 1024 * 1024)
          XCTAssertLessThanOrEqual(value.readCount, 128)
          if confidence == .unknown {
            XCTAssertNil(value.duration)
            XCTAssertNil(catalog.capabilities.knownTimeRange)
          } else {
            XCTAssertNotNil(value.duration)
            XCTAssertNotNil(catalog.capabilities.knownTimeRange)
          }
          received.fulfill()
          return
        case .failed(let failure, _):
          XCTFail("worker failed: \(failure)")
          received.fulfill()
          return
        default: break
        }
      }
    }
    worker.start(
      source: try PreparedSource(source), purpose: .prepare, serviceID: 1, generation: 1)
    await fulfillment(of: [received], timeout: 4)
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
  }
  private actor HeaderCalls {
    var count = 0
    func next() -> Int {
      count += 1
      return count
    }
  }
  func testDurationOpenDeadlineAndStopCancelBothReaders() async throws {
    for cancel in [false, true] {
      let data = try Data(
        contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts"))
      let server = try HTTPFixtureServer(.range, body: data)
      defer { server.stop() }
      let calls = HeaderCalls()
      let entering = expectation(description: "independent probe opening")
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
      let worker = MediaWorker()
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
        source: try PreparedSource(.http(request)), purpose: .prepare,
        serviceID: 1, generation: 1)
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
  func testProbeSourceChangeFailsPreparation() async throws {
    let data = try Data(contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts"))
    let server = try HTTPFixtureServer(.reopenChanged, body: data)
    defer { server.stop() }
    let worker = MediaWorker()
    let failed = expectation(description: "validated probe source changed")
    let consumer = Task {
      for await event in worker.events {
        worker.events.acknowledgeUnstaged(event)
        if case .failed(let failure, _) = event {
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
      source: try PreparedSource(.http(HTTPRequest(url: server.url, kind: .recording))),
      purpose: .prepare, serviceID: 1, generation: 1)
    await fulfillment(of: [failed], timeout: 2)
    worker.cancel()
    await worker.join()
    consumer.cancel()
    await consumer.value
    XCTAssertEqual(server.requests.count, 2)
  }
  func testUnknownTimeIsOwnedAndDoesNotCreateSeekRange() throws {
    var value = KirinoRecordingTimeInfo()
    value.source.value = 42
    value.revision = 7
    value.reason = KIRINO_TIME_NO_TIMESTAMPS
    let copy = RecordingTimeInformation(value)
    value.source.value = 99
    XCTAssertEqual(copy.sourceID.value, 42)
    XCTAssertNil(copy.duration)
    XCTAssertNil(copy.knownSeekRange)
    XCTAssertEqual(copy.reason, .noTimestamps)
  }
}
