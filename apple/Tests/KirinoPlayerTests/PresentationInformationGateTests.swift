// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class PresentationInformationGateTests: XCTestCase {
  private func signature(displayed: Int64?, content: UInt64 = 0) -> InformationObservationSignature
  {
    .init(
      scope: .init(sourceID: nil, generation: 1, epoch: 1, acquisitionEpoch: 1),
      state: .playing, input: 0, tracks: 0, content: content, acquisition: 0, clock: 0,
      history: 0, caption: 0,
      displayed: displayed.map { PlaybackTime(value: $0, timescale: 30, epoch: 1, valid: true) },
      materialization: 3)
  }

  func testDisplayedFrameChangesAreLimited() {
    var gate = PresentationInformationGate()
    let start = ContinuousClock.now
    var last = signature(displayed: 0)
    XCTAssertNil(gate.delay(signature(displayed: 0), after: nil, now: start))
    var allowed = 0
    for frame in 1...60 {
      let now = start + .milliseconds(frame * 16)
      let next = signature(displayed: Int64(frame))
      if gate.delay(next, after: last, now: now) == nil {
        allowed += 1
        last = next
      }
    }
    XCTAssertGreaterThanOrEqual(allowed, 3)
    XCTAssertLessThanOrEqual(allowed, 4)
  }

  func testDeferredChangeReportsRemainingDelay() {
    var gate = PresentationInformationGate()
    let start = ContinuousClock.now
    let first = signature(displayed: 0)
    XCTAssertNil(gate.delay(first, after: nil, now: start))
    let delay = gate.delay(signature(displayed: 1), after: first, now: start + .milliseconds(100))
    XCTAssertEqual(delay, PresentationInformationGate.interval - .milliseconds(100))
  }

  func testOtherChangesAreNotDelayed() {
    var gate = PresentationInformationGate()
    let start = ContinuousClock.now
    let first = signature(displayed: 0)
    XCTAssertNil(gate.delay(first, after: nil, now: start))
    XCTAssertNil(
      gate.delay(signature(displayed: 1, content: 1), after: first, now: start + .milliseconds(1)))
    XCTAssertNil(
      gate.delay(signature(displayed: nil, content: 1), after: first, now: start + .milliseconds(2))
    )
  }
}
