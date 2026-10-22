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
  private func controls(
    _ session: PlaybackSession, dvr: DVRSession, position: DVRPosition,
    range: DVRRange, destination: URL
  ) async throws {
    _ = try await session.enterDVR(dvr)
    let result = try await session.playDVR(dvr, at: position)
    let _: DVRPosition = result.accessPoint
    let _: PlaybackTime = result.actual.time
    _ = try await session.seekDVR(to: position)
    try await session.returnToLive()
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
