// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class TSWriteJobTests: XCTestCase, @unchecked Sendable {
  private func archive() throws -> (LiveInputSession, NativeDVRScope) {
    let input = try LiveInputSession(
      request: HTTPRequest(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 16 * 1024 * 1024))
    let scope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(pastBufferBytes: 188 * 128, futureBufferBytes: 188 * 128),
        resourceLimits: .init(maxTotalBytes: 8 * 1024 * 1024)), input: input)
    let data = dvrTransport()
    try data.withUnsafeBytes {
      try checkDVRResult(
        kirino_dvr_feed(
          scope.handle,
          $0.bindMemory(to: UInt8.self).baseAddress, data.count, 0, nil), operation: .feed,
        stage: .feed)
    }
    return (input, scope)
  }
  func testExportResultRetainsBudgetAndOriginalBytes() async throws {
    let (input, scope) = try archive()
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    let range = try XCTUnwrap(snapshot.ranges.first)
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: path) }
    var request = range.native
    var handle: OpaquePointer?
    try path.path.withCString {
      try checkDVRResult(
        kirino_dvr_export_create(scope.handle, &request, $0, nil, &handle, nil), operation: .export,
        stage: .exportCreate)
    }
    let job = TSWriteJob(
      native: NativeWriteJob(handle: handle!, scope: scope), recording: false, onCompletion: {})
    do {
      try await job.finish()
      XCTFail("export accepted finish")
    } catch {}
    let result = await job.result()
    XCTAssertEqual(result.end, .completed)
    let bytes = try Data(contentsOf: path)
    XCTAssertEqual(bytes, dvrTransport().prefix(Int(result.completePacketBytes)))
    XCTAssertEqual(result.fileSize, UInt64(bytes.count))
    XCTAssertEqual(result.bootstrapReason, .available)
    inputAssertTrue(await input.statistics().reservedBytes >= 8 * 1024 * 1024)
  }
  func testCancellingResultWaiterDoesNotCancelRecording() async throws {
    let (_, scope) = try archive()
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: path) }
    var start = KirinoDVRRecordingStart(kind: KIRINO_DVR_RECORD_LIVE_EDGE, position: .init())
    var handle: OpaquePointer?
    try path.path.withCString {
      try checkDVRResult(
        kirino_dvr_record_create(scope.handle, &start, $0, nil, &handle, nil), operation: .record,
        stage: .recordCreate)
    }
    let job = TSWriteJob(
      native: NativeWriteJob(handle: handle!, scope: scope), recording: true, onCompletion: {})
    let waiting = Task { await job.result() }
    waiting.cancel()
    try await job.finish()
    let result = await waiting.value
    XCTAssertEqual(result.end, .finished)
    XCTAssertTrue(result.recording)
    XCTAssertEqual(result.bootstrapReason, .insufficientBootstrap)
  }

  func testExportReportsNamedOpenFailure() async throws {
    let (_, scope) = try archive()
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    var range = try XCTUnwrap(snapshot.ranges.first).native
    let destination = FileManager.default.temporaryDirectory
      .appendingPathComponent(UUID().uuidString, isDirectory: true)
      .appendingPathComponent("recording.ts")
    var handle: OpaquePointer?
    try destination.path.withCString {
      try checkDVRResult(
        kirino_dvr_export_create(scope.handle, &range, $0, nil, &handle, nil),
        operation: .export, stage: .exportCreate)
    }
    let job = TSWriteJob(
      native: NativeWriteJob(handle: try XCTUnwrap(handle), scope: scope), recording: false,
      onCompletion: {})
    let result = await job.result()
    XCTAssertEqual(result.end, .openFailed)
    XCTAssertFalse(result.destinationCreated)
  }

  func testParentReservationOutlivesProducerUntilResultReleased() async throws {
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer {
      if FileManager.default.fileExists(atPath: path.path) {
        try? FileManager.default.removeItem(at: path)
      }
    }
    func terminalResult() async throws -> (LiveInputSession, TSWriteResult) {
      let (input, scope) = try archive()
      let snapshot = try scope.snapshot(lifecycle: .receiving)
      var range = try XCTUnwrap(snapshot.ranges.first).native
      var handle: OpaquePointer?
      try path.path.withCString {
        try checkDVRResult(
          kirino_dvr_export_create(scope.handle, &range, $0, nil, &handle, nil), operation: .export,
          stage: .exportCreate)
      }
      let job = TSWriteJob(
        native: NativeWriteJob(handle: handle!, scope: scope), recording: false, onCompletion: {})
      return (input, await job.result())
    }
    var retained: (LiveInputSession, TSWriteResult)? = try await terminalResult()
    let input = retained!.0
    let held = await input.statistics()
    XCTAssertEqual(held.reservedBytes, 8 * 1024 * 1024)
    XCTAssertLessThan(held.residentBytes, held.reservedBytes)
    retained = nil
    let deadline = ContinuousClock.now + .seconds(1)
    while await input.statistics().reservedBytes != 0, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await input.statistics().reservedBytes, 0)
  }

}
