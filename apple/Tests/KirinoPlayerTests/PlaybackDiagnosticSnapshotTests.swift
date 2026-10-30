// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation
  import CoreMedia
  import XCTest
  @testable import KirinoPlayer

  final class PlaybackDiagnosticSnapshotTests: XCTestCase {
    func testDiagnosticsDoNotStartOrConsumeInput() throws {
      let request = HTTPRequest(
        url: URL(string: "https://example.invalid/private?token=SENTINEL")!, kind: .live)
      let input = HTTPInput(request: request, capacity: 128)
      for _ in 0..<100 {
        let snapshot = input.diagnosticSnapshot()
        XCTAssertEqual(snapshot.phase, "idle")
        XCTAssertEqual(snapshot.transportBytes, 0)
        XCTAssertEqual(snapshot.bufferedBytes, 0)
        XCTAssertFalse(
          try String(decoding: JSONEncoder().encode(snapshot), as: UTF8.self).contains("SENTINEL"))
      }
      input.cancel()
      XCTAssertEqual(input.diagnosticSnapshot().phase, "cancelled")
      let buffer = InputBuffer(capacity: 16)
      XCTAssertTrue(buffer.appendWithoutWaiting(Data([1, 2, 3])))
      for _ in 0..<100 { XCTAssertEqual(buffer.diagnosticSnapshot().bufferedBytes, 3) }
      XCTAssertEqual(buffer.position, 0)
      XCTAssertEqual(buffer.bufferedBytes, 3)
    }

    func testRetiredProducerCannotReplaceCurrentScope() {
      let publisher = InputDiagnosticPublisher()
      publisher.activate(revision: 2)
      var old = PlaybackVideoInputSnapshot(observedAt: 1, sourceKind: "httpLive")
      old.connectionRevision = 1
      old.transportBytes = 99
      XCTAssertFalse(publisher.publish(old, revision: 1))
      XCTAssertEqual(publisher.load().connectionRevision, 2)
      var current = old
      current.connectionRevision = 2
      XCTAssertTrue(publisher.publish(current, revision: 2))
      XCTAssertEqual(publisher.load().transportBytes, 99)
    }

    func testPreparedFileSnapshotDoesNotOpenMissingFile() throws {
      let source = try PreparedSource(
        PlaybackSourceContext(.file(URL(fileURLWithPath: "/does-not-exist/SENTINEL.ts"))),
        service: .automatic, capacity: 1024)
      XCTAssertEqual(source.diagnosticSnapshot().sourceKind, "file")
      XCTAssertNil(source.diagnosticSnapshot().transportBytes)
      XCTAssertFalse(
        try String(decoding: JSONEncoder().encode(source.diagnosticSnapshot()), as: UTF8.self)
          .contains("SENTINEL"))
    }

    func testReservationSnapshotAndRelease() throws {
      let admission = MediaAdmission(limits: .init())
      admission.accept(generation: 1, epoch: 1, audio: 0, video: 0)
      let key = MediaDeliveryKey(generation: 1, epoch: 1, revision: 0, sequence: 1, kind: .video)
      let permit = try XCTUnwrap(
        admission.reserve(
          key, bytes: 100,
          presentationTime: .invalid, duration: .invalid))
      XCTAssertEqual(admission.diagnosticSnapshot().videoCount, 1)
      XCTAssertEqual(admission.diagnosticSnapshot().videoBytes, 100)
      permit.release()
      XCTAssertEqual(admission.diagnosticSnapshot().videoCount, 0)
    }

    func testLiveBudgetSummaryDoesNotCallResidentProbe() throws {
      let called = DiagnosticMailbox(false)
      let budget = LiveInputBudget(1024)
      let reservation = try budget.reserve(64, resident: false)
      reservation.setResidentProbe {
        called.publish(true)
        return 32
      }
      XCTAssertEqual(budget.diagnosticReservations().used, 64)
      XCTAssertFalse(called.load())
      withExtendedLifetime(reservation) {}
    }

    func testLiveQueuesRemainSeparateAndUnconsumed() {
      let fanout = LiveInputFanout()
      let a = UUID()
      let b = UUID()
      let playback = fanout.add(a, capacity: 32)
      let capture = fanout.add(b, capacity: 32)
      fanout.setDiagnosticKind(a, kind: .livePlayback)
      fanout.setDiagnosticKind(b, kind: .captureFeed)
      fanout.publish(Data([1, 2, 3]), offset: 0)
      _ = playback.read(1)
      XCTAssertEqual(fanout.diagnosticQueueBytes().playback, 2)
      XCTAssertEqual(fanout.diagnosticQueueBytes().capture, 3)
      XCTAssertEqual(playback.bufferedBytes, 2)
      XCTAssertEqual(capture.bufferedBytes, 3)
    }

    func testFlushPublishesBeforeWaiting() async {
      let backend = await FakeOutput()
      let output = await AppleOutput(backend: backend)
      let task = Task { await output.beginEpoch(at: .zero, epoch: 1, preservingFrozen: false) }
      while !(await backend.isFlushing) { await Task.yield() }
      XCTAssertEqual(output.diagnosticMailbox.load()?.flushing, true)
      await backend.completeFlush()
      _ = await task.value
      XCTAssertEqual(output.diagnosticMailbox.load()?.flushing, false)
    }

    @OutputActor func testLastEnqueueOutcomeSurvivesThrottleAndObservation() async throws {
      let backend = await OutputActor.run {
        let b = FakeOutput()
        b.autoComplete = true
        return b
      }
      let output = await AppleOutput(backend: backend)
      _ = await output.beginEpoch(at: .zero, epoch: 1, preservingFrozen: false)
      let sample = try SyntheticSamples.video()
      let accepted = await output.enqueueVideo(sample, output: .normal, epoch: 1)
      XCTAssertEqual(accepted, .accepted)
      try await Task.sleep(for: .milliseconds(1050))
      _ = await output.observePresentation(output: .normal)
      XCTAssertEqual(output.diagnosticMailbox.load()?.enqueueOutcome, "accepted")
      await output.setRouteBlocked(true, revision: 1)
      let rejected = await output.enqueueVideo(sample, output: .normal, epoch: 1)
      XCTAssertEqual(rejected, .backpressure)
      try await Task.sleep(for: .milliseconds(1050))
      _ = await output.observePresentation(output: .normal)
      XCTAssertEqual(output.diagnosticMailbox.load()?.enqueueOutcome, "backpressure")
      XCTAssertNotNil(output.diagnosticMailbox.load()?.enqueueObservedAt)
      output.setRouteBlocked(false, revision: 2)
      backend.videoResult = .failed
      XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 1), .failed)
      XCTAssertEqual(output.diagnosticMailbox.load()?.enqueueOutcome, "failed")
      _ = await output.beginEpoch(at: .zero, epoch: 2, preservingFrozen: false)
      XCTAssertNil(output.diagnosticMailbox.load()?.enqueueOutcome)
      _ = output.enqueueVideo(sample, output: .normal, epoch: 1)
      try await Task.sleep(for: .milliseconds(1050))
      _ = output.observePresentation(output: .normal)
      XCTAssertNil(output.diagnosticMailbox.load()?.enqueueOutcome)
    }

    func testReadinessIsIndependentOfAvailableRendererState() async {
      await OutputActor.run {
        let backend = FakeOutput()
        backend.videoResult = .backpressure
        XCTAssertEqual(backend.normalVideoState, .available)
        XCTAssertEqual(backend.diagnosticSnapshot().ready, false)
        let output = AppleOutput(backend: backend)
        _ = output.observePresentation(output: .normal)
        XCTAssertEqual(output.diagnosticMailbox.load()?.ready, false)
      }
    }
  }
#endif
