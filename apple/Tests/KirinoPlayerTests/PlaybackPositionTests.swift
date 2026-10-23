// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackPositionTests: XCTestCase, @unchecked Sendable {
  private func stamp(_ offset: Int64, at seconds: Int64 = 10, revision: UInt64 = 1)
    -> MediaSourceStamp
  {
    MediaSourceStamp(
      .init(
        observation: .init(source: .init(value: 1), acquisition_epoch: 1), physical_offset: offset),
      workerGeneration: 2, nativeEpoch: 3, trackRevision: revision,
      pts: .init(value: seconds, timescale: 1, epoch: 3),
      duration: .init(value: 1, timescale: 1, epoch: 3))
  }
  private let scope = PositionScope(
    source: .init(value: 1), generation: 2, epoch: 3, nativeEpoch: 3, trackRevision: 1, kind: .video
  )
  func testReadAheadDoesNotAdvancePositionAndGapHoldsValue() {
    var tracker = PlaybackPositionTracker()
    let first = tracker.update(
      clock: .init(value: 105, timescale: 10, epoch: 3), sample: stamp(400),
      origin: .unobserved, capabilities: nil, scope: scope, state: .playing)
    XCTAssertEqual(first.bytePosition?.offset, 400)
    XCTAssertEqual(first.bytePosition?.basis, .sample)
    let gap = tracker.update(
      clock: .init(value: 12, timescale: 1, epoch: 3), sample: nil,
      origin: .unobserved, capabilities: nil, scope: scope, state: .buffering)
    XCTAssertEqual(gap.bytePosition?.offset, 400)
    XCTAssertEqual(gap.bytePosition?.basis, .heldSample)
    let again = tracker.update(
      clock: .init(value: 12, timescale: 1, epoch: 3), sample: nil,
      origin: .unobserved, capabilities: nil, scope: scope, state: .buffering)
    XCTAssertEqual(again.revision, gap.revision)
  }
  func testTrackAndEpochRejectOldStamp() {
    var tracker = PlaybackPositionTracker()
    let result = tracker.update(
      clock: .init(value: 10, timescale: 1, epoch: 3), sample: stamp(400, revision: 0),
      origin: .unobserved, capabilities: nil, scope: scope, state: .playing)
    XCTAssertNil(result.bytePosition)
  }
  func testEightSubscribersAndNinthThrows() throws {
    let updates = PositionUpdates()
    let current = PlaybackPositionTracker().current
    let streams = try (0..<8).map { _ in try updates.stream(initial: current) }
    XCTAssertThrowsError(try updates.stream(initial: current))
    withExtendedLifetime(streams) {}
  }
  func testSubscriptionStartsWithAtomicCurrentValue() async throws {
    let output = await FakeOutput()
    let controlled = await AppleOutput(backend: output)
    let session = PlaybackSession(output: controlled, workerFactory: { FakeMediaWorker() })
    let stream = try await session.positionUpdates()
    var iterator = stream.makeAsyncIterator()
    let first = await iterator.next()
    XCTAssertEqual(first?.state, .idle)
    XCTAssertNil(first?.sourceID)
    let current = await session.position()
    XCTAssertEqual(first, current)
  }
  func testClockSelectsReorderedSampleWithoutDisplayedImage() {
    var tracker = PlaybackPositionTracker()
    _ = tracker.update(
      clock: .init(value: 10, timescale: 1, epoch: 3), sample: stamp(900), origin: .unobserved,
      capabilities: nil, scope: scope, state: .playing)
    let next = tracker.update(
      clock: .init(value: 11, timescale: 1, epoch: 3), sample: stamp(500, at: 11),
      origin: .unobserved, capabilities: nil, scope: scope, state: .playing)
    XCTAssertEqual(next.bytePosition?.offset, 500)
    XCTAssertEqual(next.bytePosition?.basis, .sample)
  }
  func testLateTOTChangesSnapshotWithStationaryClockAndStopClearsDate() {
    var tracker = PlaybackPositionTracker()
    var origin = KirinoRecordingOriginView()
    origin.source.value = 1
    origin.estimated_utc = .init(value: 100, timescale: 1, epoch: 0, valid: true)
    origin.state = KIRINO_RECORDING_ORIGIN_ESTIMATED
    let value = tracker.update(
      clock: .invalid, sample: nil, origin: RecordingStartInformation(origin), capabilities: nil,
      scope: scope, state: .paused)
    XCTAssertNotNil(value.recordingStart.estimatedDate)
    let stopped = tracker.update(
      clock: .invalid, sample: nil, origin: RecordingStartInformation(origin), capabilities: nil,
      scope: scope, state: .idle)
    XCTAssertNil(stopped.recordingStart.estimatedDate)
    XCTAssertNil(stopped.sourceID)
  }
  func testSlowSubscriberKeepsNewestOnly() async throws {
    let updates = PositionUpdates()
    var current = PlaybackPositionTracker().current
    let stream = try updates.stream(initial: current)
    for revision in 1...10 {
      current.revision = UInt64(revision)
      updates.publish(current)
    }
    var iterator = stream.makeAsyncIterator()
    let result = await iterator.next()
    XCTAssertEqual(result?.revision, 10)
  }

}
