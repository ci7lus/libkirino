// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingTimeRetentionTests: XCTestCase {
  private func measured(_ confidence: KirinoDurationConfidence = KIRINO_DURATION_ESTIMATED)
    -> KirinoRecordingTimeInfo
  {
    var time = KirinoRecordingTimeInfo()
    time.source.value = 1
    time.revision = 7
    time.head_observation.source.value = 1
    time.head_observation.acquisition_epoch = 2
    time.tail_observation.source.value = 1
    time.tail_observation.acquisition_epoch = 3
    time.duration = KirinoTime(value: 20, timescale: 1, epoch: 0, valid: true)
    time.observed_start = KirinoTime(value: 0, timescale: 1, epoch: 0, valid: true)
    time.observed_end = time.duration
    time.confidence = confidence
    time.basis = KIRINO_TIME_BOUNDED_ENDPOINTS
    time.reason = KIRINO_TIME_INCOMPLETE
    time.time_seek_supported = true
    time.known_seek_range = true
    time.read_bytes = 823296
    time.read_count = 31
    return time
  }
  private func current(discontinuous: Bool = false) -> KirinoRecordingTimeInfo {
    var time = KirinoRecordingTimeInfo()
    time.source.value = 1
    time.revision = 7
    time.head_observation.source.value = 1
    time.head_observation.acquisition_epoch = 4
    time.time_seek_supported = true
    time.reason = discontinuous ? KIRINO_TIME_DISCONTINUITY : KIRINO_TIME_INCOMPLETE
    time.media_timeline_discontinuous = discontinuous
    return time
  }
  func testNewObservationRetainsMeasuredEvidenceWhenNativeRevisionsCollide() throws {
    var state = RecordingTimeState()
    state.update(measured(), sourceConsistent: true)
    let before = try XCTUnwrap(state.latest)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(), sourceConsistent: true)
    let after = try XCTUnwrap(state.latest)
    XCTAssertEqual(after.duration, before.duration)
    XCTAssertEqual(after.knownSeekRange, before.knownSeekRange)
    XCTAssertEqual(after.headObservation, before.headObservation)
    XCTAssertEqual(after.tailObservation, before.tailObservation)
    XCTAssertEqual(after.readBytes, before.readBytes)
    XCTAssertEqual(after.readCount, before.readCount)
    XCTAssertGreaterThan(after.revision, before.revision)
    state.update(current(), sourceConsistent: true)
    XCTAssertEqual(state.latest?.revision, after.revision)
  }
  func testCurrentDiscontinuityInvalidatesEstimatedEvidenceAcrossObservations() {
    var state = RecordingTimeState()
    state.update(measured(), sourceConsistent: true)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(discontinuous: true), sourceConsistent: true)
    XCTAssertNil(state.latest?.duration)
    XCTAssertNil(state.latest?.knownSeekRange)
    XCTAssertEqual(state.latest?.reason, .discontinuity)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, true)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(), sourceConsistent: true)
    XCTAssertNil(state.latest?.duration)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, false)
  }
  func testMeasuredEstimatedDurationSurvivesInvalidCurrentClock() {
    var state = RecordingTimeState()
    var estimate = measured()
    estimate.media_timeline_discontinuous = true
    state.update(estimate, sourceConsistent: true)
    XCTAssertEqual(state.latest?.duration?.value, 20)
    XCTAssertEqual(state.latest?.confidence, .estimated)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, true)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(), sourceConsistent: true)
    XCTAssertEqual(state.latest?.duration?.value, 20)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, false)
  }
  func testConfirmedDurationRetainsCurrentDiscontinuityAndThenRecovers() {
    var state = RecordingTimeState()
    state.update(measured(KIRINO_DURATION_CONFIRMED), sourceConsistent: true)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(discontinuous: true), sourceConsistent: true)
    XCTAssertEqual(state.latest?.duration?.value, 20)
    XCTAssertEqual(state.latest?.confidence, .confirmed)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, true)
    state.beginObservation(retainingMeasurement: true)
    state.update(current(), sourceConsistent: true)
    XCTAssertEqual(state.latest?.duration?.value, 20)
    XCTAssertEqual(state.latest?.mediaTimelineDiscontinuous, false)
  }
  func testInconsistentOrChangedSourceDoesNotReuseMeasuredEvidence() {
    for invalidation in 0..<3 {
      var state = RecordingTimeState()
      state.update(measured(), sourceConsistent: true)
      state.beginObservation(retainingMeasurement: true)
      var next = current()
      if invalidation == 1 { next.reason = KIRINO_TIME_SOURCE_CHANGED }
      if invalidation == 2 { next.source.value = 2 }
      state.update(next, sourceConsistent: invalidation != 0)
      XCTAssertNil(state.latest?.duration)
      XCTAssertNil(state.latest?.knownSeekRange)
      state.update(current(), sourceConsistent: true)
      XCTAssertNil(state.latest?.duration)
    }
  }
}
