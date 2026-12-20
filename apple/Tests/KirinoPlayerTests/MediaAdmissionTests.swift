// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import XCTest

@testable import KirinoPlayer

final class MediaAdmissionTests: XCTestCase {
  private func key(_ kind: PlaybackTrack.Kind, _ sequence: UInt64, epoch: UInt64 = 1)
    -> MediaDeliveryKey
  {
    MediaDeliveryKey(generation: 1, epoch: epoch, revision: 0, sequence: sequence, kind: kind)
  }
  private func reserveVideo(_ ledger: MediaAdmission, sequence: UInt64, pts: Int64)
    -> MediaReservation?
  {
    ledger.reserve(
      key(.video, sequence), bytes: 16,
      presentationTime: PlaybackTime(value: pts, timescale: 1000, epoch: 1),
      duration: PlaybackTime(value: 16, timescale: 1000))
  }
  func testSteadyMonitorRetriesBeforeQueuedVideoRunsOutAtPlaybackRate() {
    let limits = PlaybackLimits(connectionTimeout: .seconds(1))
    func interval(_ milliseconds: Int64, rate: Double = 1) -> Int {
      limits.steadyMonitorInterval(
        videoLead: CMTime(value: milliseconds, timescale: 1000), rate: rate
      ).milliseconds
    }
    XCTAssertEqual(interval(40), limits.monitorMilliseconds)
    XCTAssertEqual(interval(100), limits.steadyMonitorMilliseconds)
    XCTAssertEqual(interval(100, rate: 2), limits.monitorMilliseconds)
    XCTAssertEqual(interval(-10), limits.monitorMilliseconds)
    XCTAssertEqual(interval(40, rate: 0), limits.steadyMonitorMilliseconds)
    XCTAssertEqual(
      limits.steadyMonitorInterval(videoLead: .invalid, rate: 1).milliseconds,
      limits.steadyMonitorMilliseconds)
  }

  func testSteadyMonitorProtectsTheLastLongWaitBeforeVideoRunsLow() {
    let limits = PlaybackLimits()
    // With 82 ms queued, a 33 ms wait coalesced for another two periods loses the next field.
    let lead = CMTime(value: 82, timescale: 1000)
    let interval = limits.steadyMonitorInterval(videoLead: lead, rate: 1)
    XCTAssertEqual(interval.milliseconds, limits.steadyMonitorMilliseconds)
    XCTAssertTrue(interval.protectsVideoDeadline)
    XCTAssertTrue(limits.steadyMonitorInterval(videoLead: lead, rate: 2).protectsVideoDeadline)
    XCTAssertFalse(limits.steadyMonitorInterval(videoLead: lead, rate: 0.5).protectsVideoDeadline)
    XCTAssertFalse(limits.steadyMonitorInterval(videoLead: lead, rate: 0).protectsVideoDeadline)
    XCTAssertFalse(limits.steadyMonitorInterval(videoLead: .invalid, rate: 1).protectsVideoDeadline)
  }

  func testVideoDemandRefillsInBatchesBetweenWatermarks() throws {
    let limits = PlaybackLimits()
    let ledger = MediaAdmission(limits: limits)
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let capacity = limits.pendingCount(.video)
    var held: [MediaReservation] = []
    for sequence in 0..<capacity {
      XCTAssertTrue(ledger.wants(.video), "demand stopped before the queue filled")
      held.append(try XCTUnwrap(reserveVideo(ledger, sequence: UInt64(sequence), pts: 0)))
    }
    XCTAssertFalse(ledger.wants(.video))
    while held.count > capacity / 2 + 1 {
      held.removeFirst().release()
      XCTAssertFalse(ledger.wants(.video), "one consumed frame restarted decoding")
    }
    held.removeFirst().release()
    XCTAssertTrue(ledger.wants(.video), "demand did not resume at the low watermark")
    var sequence = UInt64(capacity)
    while held.count < capacity {
      XCTAssertTrue(ledger.wants(.video), "refill stopped before the queue filled")
      held.append(try XCTUnwrap(reserveVideo(ledger, sequence: sequence, pts: 0)))
      sequence += 1
    }
    XCTAssertFalse(ledger.wants(.video))
  }
  func testReleaseAboveLowWatermarkDoesNotWakeTheWorker() throws {
    let limits = PlaybackLimits()
    let ledger = MediaAdmission(limits: limits)
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    var held = try (0..<limits.pendingCount(.video)).map {
      try XCTUnwrap(reserveVideo(ledger, sequence: UInt64($0), pts: 0))
    }
    let woke = expectation(description: "worker woke")
    woke.isInverted = true
    let waiting = Thread {
      ledger.wait()
      woke.fulfill()
    }
    waiting.start()
    Thread.sleep(forTimeInterval: 0.005)
    held.removeFirst().release()
    wait(for: [woke], timeout: 0.03)
    ledger.cancel()
  }
  func testPiPClockPacesVideoEvenWithNormalCapacity() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 64))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true)
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000, epoch: 99))
    XCTAssertNil(reserveVideo(ledger, sequence: 1, pts: 1033))
    let due = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1032))
    XCTAssertTrue(due.staged)
  }
  func testNormalOnlyRetainsPrefetchAndBlockedPiPAllowsDueNormalAndPCM() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 64))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000, epoch: 99))
    let prefetched = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1500))
    XCTAssertTrue(prefetched.staged)
    prefetched.release()
    ledger.configurePiP(enabled: true, ready: false)
    XCTAssertNil(reserveVideo(ledger, sequence: 2, pts: 1500))
    let due = try XCTUnwrap(reserveVideo(ledger, sequence: 2, pts: 1016))
    XCTAssertTrue(due.staged)
    let audio = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 3), bytes: 16, presentationTime: .invalid, duration: .invalid))
    XCTAssertTrue(audio.staged)
  }
  func testPiPDoesNotConsumeFutureVideoWhileNormalStagingIsFull() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true)
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000, epoch: 99))
    let normal = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1000))
    normal.releasePiP()
    XCTAssertNil(reserveVideo(ledger, sequence: 2, pts: 1500))
    normal.release()
    XCTAssertNil(reserveVideo(ledger, sequence: 2, pts: 1500))
    ledger.updatePosition(PlaybackTime(value: 1500, timescale: 1000, epoch: 99))
    let recovered = try XCTUnwrap(reserveVideo(ledger, sequence: 2, pts: 1500))
    XCTAssertTrue(recovered.staged)
  }
  func testBlockedNormalStillAllowsClockPacedPiPAndIndependentPCM() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true)
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000, epoch: 1))
    let normal = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1000))
    normal.releasePiP()
    let due = try XCTUnwrap(reserveVideo(ledger, sequence: 2, pts: 1016))
    XCTAssertFalse(due.staged)
    due.releasePiP()
    XCTAssertNil(reserveVideo(ledger, sequence: 3, pts: 1050))
    let audio = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 4), bytes: 16, presentationTime: .invalid, duration: .invalid))
    ledger.updatePosition(PlaybackTime(value: 1034, timescale: 1000, epoch: 1))
    let next = try XCTUnwrap(reserveVideo(ledger, sequence: 3, pts: 1050))
    XCTAssertFalse(next.staged)
    next.releasePiP()
    audio.release()
    normal.release()
  }
  func testPiPOnlyCanSeedBeforeClockButCannotRunAheadOfPausedClock() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true)
    let normal = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1000))
    normal.releasePiP()
    let seed = try XCTUnwrap(reserveVideo(ledger, sequence: 2, pts: 1016))
    XCTAssertFalse(seed.staged)
    seed.releasePiP()
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000, epoch: 1))
    XCTAssertNil(reserveVideo(ledger, sequence: 3, pts: 1048))
    XCTAssertNil(
      ledger.reserve(
        key(.video, 3), bytes: 16,
        presentationTime: PlaybackTime(value: 1048, timescale: 1000, epoch: 1),
        duration: .invalid))
    normal.release()
  }
  func testRefillRetainsClockAndBudgetsThenRestoresPacing() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true, ready: false)
    let position = PlaybackTime(value: 1000, timescale: 1000, epoch: 99)
    ledger.updatePosition(position)
    XCTAssertNil(reserveVideo(ledger, sequence: 1, pts: 1500))
    ledger.setRefilling(true)
    let refill = try XCTUnwrap(reserveVideo(ledger, sequence: 1, pts: 1500))
    XCTAssertTrue(refill.staged)
    XCTAssertEqual(ledger.position, position)
    XCTAssertNil(reserveVideo(ledger, sequence: 2, pts: 1600))
    ledger.setRefilling(false)
    refill.release()
    XCTAssertNil(reserveVideo(ledger, sequence: 2, pts: 1600))
    XCTAssertEqual(ledger.position, position)
    let due = try XCTUnwrap(reserveVideo(ledger, sequence: 2, pts: 1032))
    XCTAssertTrue(due.staged)
  }
  func testClockPositionSurvivesRevisionButNotNativeEpochOrGenerationChange() {
    let ledger = MediaAdmission(limits: PlaybackLimits())
    ledger.accept(generation: 1, epoch: 0, audio: 0, video: 0)
    let position = PlaybackTime(value: 1000, timescale: 1000, epoch: 1)
    ledger.updatePosition(position)
    ledger.accept(generation: 1, epoch: 0, audio: 1, video: 1)
    XCTAssertEqual(ledger.position, position)
    ledger.accept(generation: 1, epoch: 1, audio: 1, video: 1)
    XCTAssertFalse(ledger.position.valid)
    ledger.updatePosition(position)
    ledger.accept(generation: 2, epoch: 1, audio: 1, video: 1)
    XCTAssertFalse(ledger.position.valid)
  }
  func testIssuedGrantsRemainChargedAcrossSnapshotsAndKinds() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 64))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let video = try XCTUnwrap(
      ledger.reserve(
        key(.video, 1), bytes: 32 / 2, presentationTime: .invalid, duration: .invalid))
    let second = try XCTUnwrap(
      ledger.reserve(
        key(.video, 2), bytes: 16, presentationTime: .invalid, duration: .invalid))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    XCTAssertNil(
      ledger.reserve(key(.video, 3), bytes: 1, presentationTime: .invalid, duration: .invalid)
    )
    let audio = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 4), bytes: 16, presentationTime: .invalid, duration: .invalid))
    XCTAssertEqual(ledger.bytes, 48)
    video.release()
    video.release()
    XCTAssertEqual(ledger.bytes, 32)
    second.release()
    audio.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testEpochInvalidatesCreditsBeforeNewOffersAndStaleReleaseIsHarmless() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let old = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 1), bytes: 16, presentationTime: .invalid, duration: .invalid))
    ledger.accept(generation: 1, epoch: 2, audio: 0, video: 0)
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertNil(
      ledger.reserve(
        key(.audio, 2), bytes: 16, presentationTime: .invalid, duration: .invalid))
    let new = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 3, epoch: 2), bytes: 16, presentationTime: .invalid, duration: .invalid)
    )
    old.release()
    XCTAssertEqual(ledger.bytes, 16)
    new.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testRepeatedScopeKeepsStagingAndPiPCreditsCharged() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.configurePiP(enabled: true)
    let grants = try (1...3).map { sequence in
      try XCTUnwrap(
        ledger.reserve(
          key(.video, UInt64(sequence)), bytes: 16,
          presentationTime: .invalid, duration: .invalid))
    }
    XCTAssertTrue(grants[0].staged)
    XCTAssertFalse(grants[1].staged)
    XCTAssertFalse(grants[2].staged)
    let position = PlaybackTime(value: 1000, timescale: 1000, epoch: 1)
    ledger.updatePosition(position)
    for _ in 0..<3 { ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0) }
    XCTAssertEqual(ledger.position, position)
    XCTAssertEqual(ledger.bytes, 16)
    XCTAssertEqual(ledger.peakBytes, 16)
    XCTAssertFalse(ledger.wants(.video))
    XCTAssertNil(reserveVideo(ledger, sequence: 4, pts: 1000))
    grants[1].releasePiP()
    let next = try XCTUnwrap(reserveVideo(ledger, sequence: 4, pts: 1000))
    XCTAssertFalse(next.staged)
    for grant in grants {
      grant.release()
      grant.releasePiP()
    }
    next.releasePiP()
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertTrue(ledger.wants(.video))
  }
  func testIndividualRevisionChangesOnlyInvalidateTheirOwnLane() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let audio = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 1), bytes: 16,
        presentationTime: .invalid, duration: .invalid))
    let video = try XCTUnwrap(
      ledger.reserve(
        key(.video, 2), bytes: 16,
        presentationTime: .invalid, duration: .invalid))
    ledger.accept(generation: 1, epoch: 1, audio: 1, video: 0)
    XCTAssertEqual(ledger.bytes, 16)
    XCTAssertNil(
      ledger.reserve(
        key(.audio, 3), bytes: 16,
        presentationTime: .invalid, duration: .invalid))
    let newAudio = try XCTUnwrap(
      ledger.reserve(
        MediaDeliveryKey(generation: 1, epoch: 1, revision: 1, sequence: 3, kind: .audio),
        bytes: 16, presentationTime: .invalid, duration: .invalid))
    ledger.accept(generation: 1, epoch: 1, audio: 1, video: 1)
    XCTAssertEqual(ledger.bytes, 16)
    audio.release()
    video.release()
    XCTAssertEqual(ledger.bytes, 16)
    newAudio.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testNilEpochInvalidatesCreditsAndGenerationResetsPeaks() throws {
    let ledger = MediaAdmission(limits: PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let grant = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 1), bytes: 16,
        presentationTime: .invalid, duration: .invalid))
    ledger.updatePosition(PlaybackTime(value: 1000, timescale: 1000))
    ledger.accept(generation: 1, epoch: nil, audio: 0, video: 0)
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertFalse(ledger.position.valid)
    XCTAssertEqual(ledger.peakBytes, 16)
    XCTAssertEqual(ledger.peakAudioBytes, 16)
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    XCTAssertFalse(ledger.position.valid)
    XCTAssertEqual(ledger.peakBytes, 16)
    ledger.accept(generation: 2, epoch: 1, audio: 0, video: 0)
    XCTAssertEqual(ledger.peakBytes, 0)
    XCTAssertEqual(ledger.peakAudioBytes, 0)
    XCTAssertEqual(ledger.peakVideoBytes, 0)
    grant.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testHistoryTransferReturnsStagingWhileRetainingSameMedia() throws {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let ledger = MediaAdmission(limits: limits)
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    let token = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 1), bytes: 8192, presentationTime: .invalid, duration: .invalid))
    let media = OwnedMedia(
      sample: try SyntheticSamples.audio(at: .zero), kind: .audio, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 8192, staging: token)
    var pending = PendingMedia(limits: limits)
    var history = OutputHistory(maxFrames: 256, maxBytes: 64 * 1024 * 1024)
    pending.append(media)
    XCTAssertEqual(ledger.bytes, 8192)
    XCTAssertTrue(pending.remove(media))
    history.append(media)
    XCTAssertEqual(ledger.bytes, 0)
    XCTAssertTrue(history.samples.first === media)
    let next = try XCTUnwrap(
      ledger.reserve(
        key(.audio, 2), bytes: 16384, presentationTime: .invalid, duration: .invalid))
    next.release()
  }
  func testFrozenFrameSharesTheVideoHistoryAllowance() throws {
    let video = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 8192)
    var history = OutputHistory(maxFrames: 4, maxBytes: 16384)
    history.reserveFrozenVideo(bytes: 8192)
    guard case .available = history.admission(video) else {
      return XCTFail("one new video must fit")
    }
    history.append(video)
    guard case .full = history.admission(video) else {
      return XCTFail("frozen and queued video fill the lane")
    }
    XCTAssertEqual(history.bytes, 16384)
    XCTAssertEqual(history.peakBytes, 16384)
    history.reserveFrozenVideo(bytes: 0)
    guard case .available = history.admission(video) else {
      return XCTFail("display transition releases frozen credit")
    }
  }

  // With two decoded 8K frames retained, the renderer holds no frame ahead
  // of the displayed one and about a quarter of the pictures arrive late.
  // Four frames play the BS8K broadcast without a drop.
  func testDefaultOutputHistoryRetainsFour8KFrames() throws {
    let limits = PlaybackLimits()
    let frame = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 7680 * 4320 * 3)
    var history = OutputHistory(
      maxFrames: limits.maxRetainedOutputFrames, maxBytes: limits.maxRetainedOutputBytes)
    while case .available = history.admission(frame) { history.append(frame) }
    XCTAssertGreaterThanOrEqual(history.samples.count, 4)
  }

  func testFullVideoHistoryLeavesIndependentPCMAndGainCapacity() throws {
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: .zero), kind: .audio, trackID: .fixture(101),
      nativeEpoch: 1, formatID: 1, bytes: 8192)
    let budget = audio.bytes + audio.audioCopyBytes
    let video = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: budget)
    var history = OutputHistory(maxFrames: 1, maxBytes: budget)
    history.append(video)
    guard case .full = history.admission(video) else { return XCTFail("video must be full") }
    guard case .available = history.admission(audio) else {
      return XCTFail("PCM capacity belongs to audio")
    }
    history.append(audio)
    XCTAssertEqual(history.bytes, 2 * budget)
  }
}
