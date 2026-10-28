// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import XCTest
  @testable import KirinoPlayer

  final class VideoStallRecorderTests: XCTestCase {
    func sample(
      _ seconds: UInt64, accepted: UInt64 = 0, produced: UInt64 = 0,
      drops: UInt64 = 0, workerFresh: Bool = true
    ) -> PlaybackVideoDiagnosticSample {
      var value = PlaybackVideoDiagnosticSample(uptimeNanoseconds: seconds * 1_000_000_000)
      value.eligibility = .eligible
      value.clockSeconds = Double(seconds)
      value.clockObservedAt = value.uptimeNanoseconds
      value.audioSamples = seconds * 48000
      value.acceptedVideo = accepted
      value.droppedVideo = drops
      value.pendingVideoEnd = drops > 0 ? Double(seconds) - 1 : nil
      value.worker = PlaybackVideoWorkerSnapshot(
        observedAt: workerFresh ? value.uptimeNanoseconds : 0)
      value.worker?.producedVideo = produced
      value.output = PlaybackVideoOutputSnapshot(observedAt: value.uptimeNanoseconds)
      return value
    }

    func testSuspectsThreeSecondsAfterFirstProblem() {
      for stage in [
        PlaybackVideoStallStage.videoProductionNotAdvancing,
        .normalOutputNotAccepting, .lateVideoDiscard, .workerProgressUnavailable,
      ] {
        var recorder = VideoStallRecorder()
        for t in UInt64(0)...4 {
          let current = sample(
            t, produced: stage == .videoProductionNotAdvancing ? 0 : t,
            drops: stage == .lateVideoDiscard ? t : 0)
          var currentWithEvidence = current
          if stage == .workerProgressUnavailable { currentWithEvidence.worker = nil }
          let reports = recorder.sample(currentWithEvidence)
          if t < 4 {
            XCTAssertTrue(reports.isEmpty, "\(stage) at \(t)")
          } else {
            XCTAssertEqual(reports.map(\.trigger), [.suspected(stage)])
          }
        }
      }
    }

    func testHealthyProgressAndStaleWorkerWithAcceptedVideoRemainHealthy() {
      var recorder = VideoStallRecorder()
      for t in UInt64(0)...100 {
        let reports = recorder.sample(sample(t, accepted: t, produced: t, workerFresh: false))
        XCTAssertFalse(reports.contains { if case .suspected = $0.trigger { true } else { false } })
      }
    }

    func testFirstEligibleSampleAfterPauseOnlyEstablishesBaseline() {
      var recorder = VideoStallRecorder()
      var paused = sample(0)
      paused.eligibility = .paused
      _ = recorder.sample(paused)
      for t in UInt64(1)...4 { XCTAssertTrue(recorder.sample(sample(t)).isEmpty, "at \(t)") }
      XCTAssertEqual(
        recorder.sample(sample(5)).map(\.trigger), [.suspected(.videoProductionNotAdvancing)])
    }

    func testProductionResumingDoesNotResolveWithoutAcceptance() {
      var recorder = VideoStallRecorder()
      for t in UInt64(0)...4 { _ = recorder.sample(sample(t)) }
      XCTAssertTrue(recorder.sample(sample(5, produced: 10)).isEmpty)
      let resolved = recorder.sample(sample(6, accepted: 1, produced: 11))
      XCTAssertEqual(resolved.map(\.trigger), [.resolved(.progressResumed)])
      XCTAssertEqual(resolved.first?.episode?.latestStage, .normalOutputNotAccepting)
    }

    func testExclusionsAndScopeChangesInterruptOnce() {
      for reason in PlaybackVideoDiagnosticEligibility.allCases where reason != .eligible {
        var recorder = VideoStallRecorder()
        for t in UInt64(0)...4 { _ = recorder.sample(sample(t)) }
        var excluded = sample(5)
        excluded.eligibility = reason
        XCTAssertEqual(
          recorder.sample(excluded).map(\.trigger), [.resolved(.becameIneligible(reason))])
        excluded.uptimeNanoseconds += 1_000_000_000
        XCTAssertTrue(recorder.sample(excluded).isEmpty)
      }
      var recorder = VideoStallRecorder()
      for t in UInt64(0)...4 { _ = recorder.sample(sample(t)) }
      var next = sample(5)
      next.scope.generation = 1
      let reports = recorder.sample(next)
      XCTAssertEqual(reports.first?.trigger, .resolved(.scopeChanged))
      XCTAssertEqual(reports.first?.scope.generation, 0)
      XCTAssertEqual(recorder.history.count, 1)
    }

    func testHistoryAndEpisodesRemainBounded() {
      var recorder = VideoStallRecorder()
      var suspects = 0
      for t in UInt64(0)..<100000 {
        for report in recorder.sample(sample(t)) {
          if case .suspected = report.trigger { suspects += 1 }
          XCTAssertLessThanOrEqual(report.samples.count, 32)
          if report.trigger == .checkpoint { XCTAssertEqual(report.samples.count, 1) }
        }
        XCTAssertLessThanOrEqual(recorder.history.count, 32)
      }
      XCTAssertEqual(suspects, 1)
      let stopped = recorder.finish(.stopped, at: 100000_000_000_000)
      XCTAssertEqual(stopped?.trigger, .stopped)
      XCTAssertEqual(stopped?.samples.count, 32)
      XCTAssertNotNil(stopped?.episode)
      XCTAssertNil(recorder.finish(.stopped, at: 100001_000_000_000))
    }

    func testUnavailableDisplayDoesNotSuspectAndCheckpointHasLatestOnly() {
      var recorder = VideoStallRecorder()
      var checkpoint: PlaybackVideoDiagnostic?
      for t in UInt64(0)...30 {
        var value = sample(t, accepted: t, produced: t)
        value.output?.displayedSampleSerial = 7
        checkpoint = recorder.sample(value).first ?? checkpoint
      }
      XCTAssertEqual(checkpoint?.trigger, .checkpoint)
      XCTAssertEqual(checkpoint?.samples.count, 1)
      XCTAssertEqual(checkpoint?.samples.first?.uptimeNanoseconds, 30_000_000_000)
    }

    func testOutputLivenessDoesNotNeedFreshClockOrSecondDelay() {
      var recorder = VideoStallRecorder()
      _ = recorder.sample(sample(0))
      for t in UInt64(1)...3 {
        var value = sample(t)
        value.clockObservedAt = 0
        value.clockSeconds = 0
        value.output?.observedAt = 0
        value.outputOperationStartedAt = 0
        let reports = recorder.sample(value)
        if t < 3 {
          XCTAssertTrue(reports.isEmpty)
        } else {
          XCTAssertEqual(reports.first?.trigger, .suspected(.outputObservationUnavailable))
        }
      }
    }

    func testCounterAndTimeResetDoNotCreateStall() {
      var recorder = VideoStallRecorder()
      _ = recorder.sample(sample(10, accepted: 10, produced: 10))
      XCTAssertTrue(recorder.sample(sample(11, accepted: 0, produced: 0)).isEmpty)
      XCTAssertTrue(recorder.sample(sample(1)).isEmpty)
      XCTAssertEqual(recorder.history.count, 1)
    }

    func testMissingWorkerSnapshotIsNotCounterReset() {
      var recorder = VideoStallRecorder()
      _ = recorder.sample(sample(0, produced: 100))
      for t in UInt64(1)...4 {
        var value = sample(t)
        value.worker = nil
        let reports = recorder.sample(value)
        if t == 4 {
          XCTAssertEqual(reports.first?.trigger, .suspected(.workerProgressUnavailable))
        } else {
          XCTAssertTrue(reports.isEmpty)
        }
      }
    }

    func testReportsRoundTripAsOwnedValues() throws {
      var recorder = VideoStallRecorder()
      _ = recorder.sample(sample(0))
      let value = try XCTUnwrap(recorder.finish(.failed, at: 1))
      XCTAssertEqual(
        try JSONDecoder().decode(
          PlaybackVideoDiagnostic.self,
          from: JSONEncoder().encode(value)), value)
    }
  }
#endif
