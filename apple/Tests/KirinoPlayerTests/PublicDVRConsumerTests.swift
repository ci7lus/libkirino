// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer
import XCTest

final class PublicDVRConsumerTests: XCTestCase, @unchecked Sendable {
  func testDisabledDVRHasNoBackgroundReception() async throws {
    let input = try LiveInputSession(
      request: HTTPRequest(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: LiveInputConfiguration(maxTotalBytes: 1024 * 1024))
    let dvr = try DVRSession(
      configuration: DVRConfiguration(
        buffers:
          PlaybackBufferConfiguration(pastBufferBytes: 0, futureBufferBytes: 188 * 8)))
    try await dvr.start(input)
    let snapshot = try await dvr.snapshot()
    XCTAssertEqual(snapshot.reason, DVRReason.disabled)
    XCTAssertTrue(snapshot.ranges.isEmpty)
    XCTAssertTrue(snapshot.rangesComplete)
    let statistics = await input.statistics()
    XCTAssertEqual(statistics.activeHTTPRequests, 0)
    XCTAssertEqual(statistics.reservedBytes, 0)
    let result = await dvr.cancel()
    XCTAssertEqual(result.snapshot.availability, .disabled)
  }
  func testPublicConsumerExportsAndRetainsResultsAfterCancellation() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let original = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: original)
    defer { server.stop() }
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: LiveInputConfiguration(
        maxTotalBytes: 96 * 1024 * 1024,
        dvrIngressBytes: 4 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    let owner = try DVRSession(
      configuration: DVRConfiguration(
        buffers: PlaybackBufferConfiguration(
          pastBufferBytes: original.count + 188, futureBufferBytes: 188 * 64),
        resourceLimits: limits))
    try await owner.start(input)
    let deadline = ContinuousClock.now + .seconds(3)
    while try await owner.snapshot().ranges.isEmpty, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    _ = try await owner.finish()
    let snapshot = try await owner.snapshot()
    let range = try XCTUnwrap(snapshot.ranges.first)
    let position = try snapshot.position(in: 0, at: range.begin.time)
    XCTAssertEqual(position.sourceID, range.begin.sourceID)
    let midpoint = PlaybackTime(
      value: range.begin.time.value + (range.end.time.value - range.begin.time.value) / 2,
      timescale: range.begin.time.timescale, epoch: range.begin.time.epoch)
    let end = try snapshot.position(in: 0, at: midpoint)
    let selection = DVRRange(begin: position, end: end)
    let job = try await owner.export(selection, to: folder.appendingPathComponent("export.ts"))
    let result = await job.result()
    XCTAssertEqual(result.end, .completed)
    let saved = try XCTUnwrap(result.actualRange)
    XCTAssertLessThan(saved.end.time.value, range.end.time.value)
    XCTAssertTrue(result.flushCompleted && result.closeCompleted)
    let cancellation = await owner.cancel()
    XCTAssertEqual(cancellation.snapshot.lifecycle, .cancelled)
    XCTAssertEqual(try Data(contentsOf: result.destination).count, Int(result.completePacketBytes))
    XCTAssertGreaterThan(result.fileSize, 0)
    XCTAssertEqual(result.sourceObservation.source, range.begin.sourceID)
    XCTAssertEqual(server.requests.count, 1)
  }
  func testPublicStatusAndRestartFailureAreStructured() async throws {
    let dvr = try DVRSession(
      configuration: .init(buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0)))
    _ = await dvr.cancel()
    let state = await dvr.status()
    XCTAssertEqual(state.recordingAvailability, .blocked(.terminalState))
    do {
      let _: DVRReceptionRestartResult = try await dvr.restartReception()
      XCTFail("cancelled session restarted")
    } catch let failure as DVRFailure {
      let context: DVRFailureContext = failure.context
      XCTAssertEqual(context.operation, .restart)
      XCTAssertEqual(context.stage, .restart)
      XCTAssertEqual(context.cause, .precondition(.terminalState))
      XCTAssertEqual(context.status?.lifecycle, .cancelled)
      XCTAssertEqual(failure.kind, .invalidOperation)
    }
  }
  private func controls(
    _ session: PlaybackSession, dvr: DVRSession, position: DVRPosition,
    range: DVRRange, destination: URL
  ) async throws {
    _ = try await session.enterDVR(dvr)
    let result = try await session.playDVR(dvr, at: position)
    let _: DVRPosition = result.accessPoint
    let _: PlaybackTime = result.actual.time
    _ = try await session.seekDVR(to: position)
    let _: DVRReturnResult = try await session.returnToLive(mode: .immediate)
    let _: DVRReturnResult = try await session.returnToLive(mode: .catchUp(rate: 2))
    let _: AsyncStream<DVRReturnProgress> = session.dvrReturnUpdates()
    let job = try await dvr.export(range, to: destination, options: TSWriteOptions())
    await job.cancel()
    let saved = await job.result()
    let _: Bool = saved.partialFile
    let _: UInt64 = saved.fileSize
    let recording = try await dvr.record(from: .liveEdge, to: destination)
    try await recording.finish()
    _ = await recording.result()
  }
}
