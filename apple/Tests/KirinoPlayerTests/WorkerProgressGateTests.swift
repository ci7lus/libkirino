// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class WorkerProgressGateTests: XCTestCase {
  private func progress(
    epoch: UInt64 = 1, bytes: UInt64 = 0, audioDrained: Bool = false, overflows: UInt64 = 0,
    frames: UInt64 = 0, recoveryLimits: UInt64 = 0
  ) -> WorkerProgress {
    var native = KirinoAppleStepView()
    native.produced_video_frames = frames
    native.video_recovery_limits = recoveryLimits
    return WorkerProgress(
      epoch: epoch, audioDrained: audioDrained, videoDrained: false, inputBytes: bytes,
      audioRevision: 0, videoRevision: 0, videoOverflows: overflows,
      metrics: WorkerMetrics(native))
  }

  func testRoutineCountersAreCoalesced() {
    var gate = WorkerProgressGate()
    let start = ContinuousClock.now
    XCTAssertTrue(gate.consider(progress(), now: start))
    XCTAssertFalse(gate.consider(progress(), now: start))
    var sent = 0
    for tick in 1...60 {
      let now = start + .milliseconds(tick * 16)
      if gate.consider(progress(bytes: UInt64(tick) * 1000, frames: UInt64(tick)), now: now) {
        sent += 1
      }
    }
    XCTAssertGreaterThanOrEqual(sent, 3)
    XCTAssertLessThanOrEqual(sent, 4)
  }

  func testStateChangesAreDeliveredImmediately() {
    var gate = WorkerProgressGate()
    let now = ContinuousClock.now
    XCTAssertTrue(gate.consider(progress(), now: now))
    XCTAssertTrue(gate.consider(progress(epoch: 2), now: now))
    XCTAssertTrue(gate.consider(progress(epoch: 2, audioDrained: true), now: now))
    XCTAssertTrue(gate.consider(progress(epoch: 2, audioDrained: true, overflows: 1), now: now))
    XCTAssertTrue(
      gate.consider(
        progress(epoch: 2, audioDrained: true, overflows: 1, recoveryLimits: 1), now: now))
    XCTAssertFalse(
      gate.consider(
        progress(epoch: 2, audioDrained: true, overflows: 1, recoveryLimits: 1), now: now))
  }

  func testFirstProducedMediaIsDeliveredImmediately() {
    var gate = WorkerProgressGate()
    let now = ContinuousClock.now
    XCTAssertTrue(gate.consider(progress(), now: now))
    XCTAssertTrue(gate.consider(progress(frames: 1), now: now + .milliseconds(1)))
    XCTAssertFalse(gate.consider(progress(frames: 2), now: now + .milliseconds(2)))
  }

  func testCoalescedCountersAreNotLost() {
    var gate = WorkerProgressGate()
    let start = ContinuousClock.now
    XCTAssertTrue(gate.consider(progress(), now: start))
    XCTAssertFalse(gate.consider(progress(bytes: 10), now: start + .milliseconds(10)))
    XCTAssertTrue(gate.consider(progress(bytes: 10), now: start + .milliseconds(300)))
    XCTAssertEqual(gate.last?.inputBytes, 10)
    XCTAssertFalse(gate.consider(progress(bytes: 20), now: start + .milliseconds(310)))
    XCTAssertEqual(gate.flush(now: start + .milliseconds(320))?.inputBytes, 20)
    XCTAssertNil(gate.flush(now: start + .milliseconds(330)))
  }
}
