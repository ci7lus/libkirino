// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class ApproximateSeekTests: XCTestCase {
  private func seconds(_ n: Int64) -> PlaybackTime { .init(value: n, timescale: 1) }
  private func context(local: Bool = true, duration: Bool = true, origin: Bool = true)
    -> ApproximateSeekContext
  {
    var rate = KirinoAppleSeekRateInfo()
    rate.observation = .init(source: .init(value: 1), acquisition_epoch: 2)
    rate.epoch = 3
    rate.track = .init(source: .init(value: 1), value: 4)
    rate.available = local
    rate.byte_delta = 100
    rate.interval_us = 1_000_000
    rate.anchor_pts = .init(value: 10, timescale: 1, epoch: 3, valid: true)
    rate.anchor_offset = 1000
    let evidence = RecordingSeekRate(rate, generation: 5)
    var time = KirinoRecordingTimeInfo()
    time.source.value = 1
    if duration { time.duration = .init(value: 200, timescale: 1, epoch: 0, valid: true) }
    time.confidence = KIRINO_DURATION_ESTIMATED
    var zero = KirinoRecordingOriginView()
    if origin {
      zero.source.value = 1
      zero.media_origin = .init(value: 0, timescale: 1, epoch: 0, valid: true)
    }
    let caps = InputCapabilitySnapshot(
      sourceID: .init(value: 1), revision: 1, finite: true,
      reopenable: true, byteLength: 10000, byteSeek: .available, timeSeek: .unavailable,
      knownTimeRange: nil, identityEvidence: .init(confidence: .uncertain, basis: .none),
      evidence: .unobserved, recordingTime: RecordingTimeInformation(time))
    return .init(
      scope: evidence.scope, state: .paused, seekInFlight: false,
      capabilities: caps, origin: RecordingStartInformation(zero), anchor: nil, rate: evidence)
  }
  func testLocalRatePreferredAndOriginFreeFallback() throws {
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(toElapsed: seconds(15), context: context()).physicalOffset,
      1500)
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(toElapsed: seconds(15), context: context(origin: false))
        .physicalOffset, 750)
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(toElapsed: seconds(15), context: context(local: false))
        .physicalOffset, 750)
  }
  func testMissingEvidenceAndInvalidRequests() throws {
    let empty = context(local: false, duration: false)
    XCTAssertEqual(
      ApproximateSeekPlanner.availability(empty), .unavailable(.approximationUnavailable))
    XCTAssertThrowsError(try ApproximateSeekPlanner.plan(toElapsed: seconds(0), context: empty))
    for n: Int64 in [-1, 200, Int64.max] {
      XCTAssertThrowsError(
        try ApproximateSeekPlanner.plan(toElapsed: seconds(n), context: context()))
    }
    XCTAssertThrowsError(try ApproximateSeekPlanner.plan(toElapsed: .invalid, context: context()))
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(toElapsed: seconds(0), context: context()).physicalOffset, 0)
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(
        toElapsed: seconds(Int64.max), context: context(duration: false)
      ).physicalOffset, 9999)
  }
  func testPrepareAndScopeMismatch() throws {
    var c = context()
    c.state = .preparing
    XCTAssertEqual(ApproximateSeekPlanner.availability(c), .unavailable(.notPrepared))
    c.seekInFlight = true
    XCTAssertEqual(ApproximateSeekPlanner.availability(c), .available)
    c = context(duration: false)
    c.scope = nil
    XCTAssertNotEqual(ApproximateSeekPlanner.availability(c), .available)
  }
  func testHeldAnchorUsesItsOwnPTSAndStaleScopeCannotContribute() throws {
    var c = context(duration: false)
    let scope = try XCTUnwrap(c.scope)
    c.anchor = MediaSourceStamp(
      .init(
        observation: .init(source: .init(value: 1), acquisition_epoch: 2), physical_offset: 2500),
      workerGeneration: scope.generation, nativeEpoch: 3, trackRevision: scope.mediaRevision,
      pts: .init(value: 20, timescale: 1, epoch: 3),
      duration: .init(value: 1, timescale: 1, epoch: 3))
    XCTAssertEqual(
      try ApproximateSeekPlanner.plan(toElapsed: seconds(15), context: c).physicalOffset, 2000)
    c.scope = .init(
      observation: scope.observation, nativeEpoch: 3, serviceID: 0,
      track: scope.track, mediaRevision: 99, generation: 6)
    XCTAssertEqual(ApproximateSeekPlanner.availability(c), .unavailable(.approximationUnavailable))
  }

}
