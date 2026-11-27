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
  func testLiveRecordingAbsorbsBufferedTLVBurstWithinWriterBudget() throws {
    let packet = Data([0x7f, 0xff, 0x03, 0xfc]) + Data(repeating: 0x55, count: 1020)
    var burst = Data()
    for sequence in 0..<3072 {
      var next = packet
      next[4] = UInt8(truncatingIfNeeded: sequence >> 8)
      next[5] = UInt8(truncatingIfNeeded: sequence)
      burst.append(next)
    }
    for explicitLimit in [nil, 1 << 20] as [Int?] {
      var limits = DVRResourceLimits()
      if let explicitLimit { limits.writerQueueBytes = explicitLimit }
      let buffers = PlaybackBufferConfiguration(pastBufferBytes: 0, futureBufferBytes: 0)
      var native = try DVRConfiguration(buffers: buffers, resourceLimits: limits).native
      var dvr: OpaquePointer?
      XCTAssertEqual(kirino_dvr_create(nil, &native, &dvr, nil), KIRINO_OK)
      let scope = try XCTUnwrap(dvr)
      defer { kirino_dvr_release(scope) }
      let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
      defer { try? FileManager.default.removeItem(at: path) }
      var start = KirinoDVRRecordingStart(kind: KIRINO_DVR_RECORD_LIVE_EDGE, position: .init())
      var job: OpaquePointer?
      XCTAssertEqual(kirino_dvr_record_create(scope, &start, path.path, nil, &job, nil), KIRINO_OK)
      let writer = try XCTUnwrap(job)
      defer { kirino_ts_write_job_release(writer) }
      // The receiver drains its backlog before the writer gets another turn.
      XCTAssertEqual(kirino_ts_write_job_step(writer, nil), KIRINO_AGAIN)
      burst.withUnsafeBytes {
        XCTAssertEqual(
          kirino_dvr_feed(
            scope, $0.bindMemory(to: UInt8.self).baseAddress,
            burst.count, 0, nil), KIRINO_OK)
      }
      XCTAssertEqual(kirino_ts_write_job_finish(writer, nil), KIRINO_OK)
      XCTAssertEqual(kirino_ts_write_job_run(writer, nil), KIRINO_END)
      var result: OpaquePointer?
      XCTAssertEqual(kirino_ts_write_job_result(writer, &result, nil), KIRINO_OK)
      defer { kirino_ts_write_result_release(result) }
      let view = try XCTUnwrap(kirino_ts_write_result_view(result)).pointee
      XCTAssertEqual(view.transport, KIRINO_DVR_TRANSPORT_TLV)
      XCTAssertEqual(view.end, explicitLimit == nil ? KIRINO_TS_FINISHED : KIRINO_TS_QUEUE_LIMIT)
      XCTAssertEqual(view.unsaved_accepted_bytes, 0)
      let saved = try Data(contentsOf: path)
      if let explicitLimit {
        XCTAssertGreaterThanOrEqual(saved.count, explicitLimit - packet.count)
        XCTAssertLessThanOrEqual(saved.count, explicitLimit)
        XCTAssertEqual(saved.count % packet.count, 0)
        XCTAssertEqual(saved, burst.prefix(saved.count))
      } else {
        XCTAssertEqual(saved, burst)
      }
    }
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
