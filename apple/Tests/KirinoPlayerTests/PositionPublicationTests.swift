// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PositionPublicationTests: XCTestCase {
  private func value(
    _ ticks: Int64, state: PlaybackState = .playing, known: Bool = true,
    offset: UInt64 = 0, basis: PlaybackBytePosition.Basis = .sample
  ) -> PlaybackPositionSnapshot {
    .init(
      sourceID: .init(value: 1), generation: 1, epoch: 1, revision: UInt64(ticks), state: state,
      mediaTime: .init(value: ticks, timescale: 100),
      elapsed: known ? .init(value: ticks, timescale: 100) : nil, recordingTime: nil,
      timeFraction: nil,
      bytePosition: .init(offset: offset, length: 10000, fraction: nil, basis: basis),
      recordingStart: .unobserved,
      seekCapabilities: .init(
        elapsed: .available, byteFraction: .available, exactElapsed: .available))
  }
  func testReliabilityChangeIsPublished() {
    func snapshot(_ r: KirinoRecordingOriginReliability) -> PlaybackPositionSnapshot {
      var v = KirinoRecordingOriginView()
      v.source.value = 1
      v.state = KIRINO_RECORDING_ORIGIN_ESTIMATED
      v.estimated_utc = .init(value: 100, timescale: 1, epoch: 0, valid: true)
      v.reliability = r
      return .init(
        sourceID: .init(value: 1), generation: 1, epoch: 1, revision: 1, state: .paused,
        mediaTime: .init(value: 1, timescale: 1), elapsed: nil, recordingTime: nil,
        timeFraction: nil, bytePosition: nil,
        recordingStart: RecordingStartInformation(v),
        seekCapabilities: .init(
          elapsed: .available, byteFraction: .available, exactElapsed: .available))
    }
    var gate = PositionPublication()
    let now = ContinuousClock.now
    XCTAssertNotNil(
      gate.consider(snapshot(KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED), now: now))
    XCTAssertNil(gate.consider(snapshot(KIRINO_RECORDING_RELIABILITY_CONTINUITY_ASSUMED), now: now))
    XCTAssertNotNil(
      gate.consider(snapshot(KIRINO_RECORDING_RELIABILITY_CONTINUITY_CONTRADICTED), now: now))
  }
  func testIntegerPlaybackSecondsAtHalfNormalAndDoubleRate() {
    for rate in [0.5, 1, 2] {
      var gate = PositionPublication()
      let start = ContinuousClock.now
      var emitted: [Int64] = []
      for tick in 0...400 {
        let media = Int64(Double(tick) * rate)
        if let value = gate.consider(value(media), now: start + .milliseconds(tick * 10)) {
          emitted.append(value.elapsed!.value / 100)
        }
      }
      XCTAssertEqual(emitted, Array(0...Int64(4 * rate)))
    }
  }
  func testSeekPauseAndUnknownAreImmediateWithinSameSecond() {
    var gate = PositionPublication()
    let now = ContinuousClock.now
    XCTAssertNotNil(gate.consider(value(110), now: now))
    XCTAssertNotNil(gate.consider(value(120, state: .paused), now: now))
    XCTAssertNotNil(gate.consider(value(125, state: .paused), now: now, immediate: true))
    XCTAssertNil(gate.consider(value(125, state: .paused), now: now, immediate: true))
    XCTAssertNotNil(gate.consider(value(130, state: .paused, known: false), now: now))
    XCTAssertNotNil(gate.consider(value(130, state: .idle, known: false), now: now))
  }
  func testUnknownElapsedUsesMonotonicFallback() {
    var gate = PositionPublication()
    let now = ContinuousClock.now
    XCTAssertNotNil(gate.consider(value(0, known: false), now: now))
    XCTAssertNil(gate.consider(value(50, known: false), now: now + .milliseconds(999)))
    let published = gate.consider(value(100, known: false), now: now + .seconds(1))
    XCTAssertNotNil(published)
    XCTAssertNil(published?.elapsed)
  }
  func testCachePresenceIsImmediateAndGrowthFollowsPlaybackTicks() {
    var gate = PositionPublication()
    let now = ContinuousClock.now
    var snapshot = value(10)
    XCTAssertNotNil(gate.consider(snapshot, now: now))
    snapshot.recordingCacheByteRange = 0..<400
    XCTAssertNotNil(gate.consider(snapshot, now: now))
    snapshot.recordingCacheByteRange = 100..<500
    XCTAssertNil(gate.consider(snapshot, now: now))
    var next = value(100)
    next.recordingCacheByteRange = snapshot.recordingCacheByteRange
    XCTAssertEqual(gate.consider(next, now: now)?.recordingCacheByteRange, 100..<500)
    next.recordingCacheByteRange = nil
    XCTAssertNotNil(gate.consider(next, now: now))
    var paused = value(100, state: .paused)
    paused.recordingCacheByteRange = 100..<500
    XCTAssertNotNil(gate.consider(paused, now: now))
    paused.recordingCacheByteRange = 200..<600
    XCTAssertNotNil(gate.consider(paused, now: now))
  }
  func testByteMotionDoesNotBypassGate() {
    var gate = PositionPublication()
    let now = ContinuousClock.now
    XCTAssertNotNil(gate.consider(value(10, offset: 100), now: now))
    XCTAssertNil(gate.consider(value(20, offset: 400, basis: .heldSample), now: now))
    XCTAssertNil(gate.consider(value(30, offset: 500), now: now))
    XCTAssertEqual(gate.consider(value(100, offset: 600), now: now)?.bytePosition?.offset, 600)
  }
}
