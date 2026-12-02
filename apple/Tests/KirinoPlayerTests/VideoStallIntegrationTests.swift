// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import CoreMedia
  import Foundation
  import XCTest
  @testable import KirinoPlayer

  final class VideoStallIntegrationTests: XCTestCase, @unchecked Sendable {
    func next(_ stream: AsyncStream<PlaybackVideoDiagnostic>) async -> PlaybackVideoDiagnostic? {
      await withTaskGroup(of: PlaybackVideoDiagnostic?.self) { group in
        group.addTask {
          var iterator = stream.makeAsyncIterator()
          return await iterator.next()
        }
        group.addTask {
          try? await Task.sleep(for: .seconds(2))
          return nil
        }
        let value = await group.next() ?? nil
        group.cancelAll()
        return value
      }
    }

    func fixture() async throws -> (PlaybackSession, FakeMediaWorker, AppleOutput, FakeOutput) {
      let backend = await OutputActor.run {
        let b = FakeOutput()
        b.autoComplete = true
        return b
      }
      let output = await AppleOutput(backend: backend)
      let worker = FakeMediaWorker()
      let started = DiagnosticMailbox(false)
      let session = PlaybackSession(
        output: output,
        workerFactory: {
          if started.load() { return FakeMediaWorker() }
          started.publish(true)
          return worker
        })
      await session.useManualVideoDiagnosticTicks()
      _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
      let generation = await session.generation
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.video(),
            kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288),
          generation: generation))
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.audio(frames: 96000),
            kind: .audio, trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 384000),
          generation: generation))
      try await session.play()
      try await waitForAudio(session, samples: 96000)
      return (session, worker, output, backend)
    }

    // receive() may join an already running pump instead of waiting for its
    // output awaits. Each manual tick needs the newly submitted audio accepted.
    func waitForAudio(_ session: PlaybackSession, samples: Int) async throws {
      let deadline = ContinuousClock.now + .seconds(2)
      while await session.observation().audioSamples < samples,
        ContinuousClock.now < deadline
      {
        _ = await session.pump()
        await Task.yield()
      }
      let accepted = await session.observation().audioSamples
      XCTAssertEqual(accepted, samples)
      guard accepted == samples else { throw PlaybackFailure.invalidState }
    }

    func tick(
      _ session: PlaybackSession, _ worker: FakeMediaWorker, _ output: AppleOutput,
      _ backend: FakeOutput, time: Int64, uptime: UInt64, produced: UInt64 = 0
    ) async throws {
      await OutputActor.run { backend.currentTime = CMTime(value: time, timescale: 1) }
      let scope = await session.videoDiagnosticScope
      if time > 0 {
        let before = await session.observation().audioSamples
        _ = await session.receive(
          .media(
            OwnedMedia(
              sample: try SyntheticSamples.audio(
                at: CMTime(value: time, timescale: 1), frames: 96000),
              kind: .audio, trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 384000),
            generation: scope.generation))
        try await waitForAudio(session, samples: before + 96000)
      }
      var native = WorkerDiagnosticSnapshot(observedAt: uptime)
      native.generation = scope.generation
      native.nativeEpoch = 0
      native.producedVideo = produced
      worker.diagnosticMailbox.publish(native)
      await OutputActor.run {
        var value = backend.diagnosticSnapshot()
        value.observedAt = uptime
        value.epoch = scope.epoch
        value.videoRevision = scope.videoRevision
        output.diagnosticMailbox.publish(value)
      }
      await session.videoDiagnosticTick(at: uptime)
    }

    func testProducesTypedSuspicionWithoutChangingPlaybackAndCapturesStop() async throws {
      let (session, worker, output, backend) = try await fixture()
      let stream = await session.videoDiagnostics()
      let base = diagnosticUptime()
      let flushes = await backend.physicalFlushCount
      for t in Int64(0)...4 {
        try await tick(
          session, worker, output, backend, time: t,
          uptime: base + UInt64(t) * 1_000_000_000)
      }
      let report = await next(stream)
      XCTAssertEqual(report?.trigger, .suspected(.videoProductionNotAdvancing))
      let state = await session.state
      let finalFlushes = await backend.physicalFlushCount
      let reconnects = await session.automaticReconnectCount
      XCTAssertEqual(state, .playing)
      XCTAssertEqual(finalFlushes, flushes)
      XCTAssertEqual(reconnects, 0)
      await session.stop()
      let stopped = await next(stream)
      XCTAssertEqual(stopped?.trigger, .stopped)
      XCTAssertNotNil(stopped?.episode)
    }

    func testStopRetainsLatestFourReportsAndStreamSurvivesReuse() async throws {
      let (session, worker, output, backend) = try await fixture()
      let stream = await session.videoDiagnostics()
      let base = diagnosticUptime()
      for t in Int64(0)...8 {
        try await tick(
          session, worker, output, backend, time: t,
          uptime: base + UInt64(t) * 31_000_000_000)
      }
      await session.stop()
      var reports: [PlaybackVideoDiagnostic] = []
      for _ in 0..<4 { if let report = await next(stream) { reports.append(report) } }
      XCTAssertEqual(reports.count, 4)
      XCTAssertEqual(reports.last?.trigger, .stopped)
      XCTAssertGreaterThan(reports.last?.overwrittenReports ?? 0, 0)
      let previousScope = try XCTUnwrap(reports.last?.scope)
      _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/next"))))
      await session.videoDiagnosticTick(at: base + 300_000_000_000)
      await session.stop()
      let next = await next(stream)
      XCTAssertEqual(next?.trigger, .stopped)
      XCTAssertNotEqual(next?.scope.generation, previousScope.generation)
    }

    func testPauseAndResumeBetweenTicksInterruptsEpisodeAndAllowsNextIncident() async throws {
      let (session, worker, output, backend) = try await fixture()
      let stream = await session.videoDiagnostics()
      let base = diagnosticUptime()
      for t in Int64(0)...4 {
        try await tick(
          session, worker, output, backend, time: t, uptime: base + UInt64(t) * 1_000_000_000)
      }
      let first = await next(stream)
      XCTAssertEqual(first?.trigger, .suspected(.videoProductionNotAdvancing))
      await session.pause()
      let interrupted = await next(stream)
      XCTAssertEqual(interrupted?.trigger, .resolved(.becameIneligible(.paused)))
      try await session.play()
      for t in Int64(5)...8 {
        try await tick(
          session, worker, output, backend, time: t, uptime: base + UInt64(t) * 1_000_000_000)
      }
      let nextIncident = await next(stream)
      XCTAssertEqual(nextIncident?.trigger, .suspected(.videoProductionNotAdvancing))
      await session.stop()
    }

    func testStopCapturesCountersBetweenPeriodicTicks() async throws {
      let (session, worker, output, backend) = try await fixture()
      let stream = await session.videoDiagnostics()
      try await tick(session, worker, output, backend, time: 0, uptime: diagnosticUptime())
      let generation = await session.generation
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.audio(at: CMTime(value: 1, timescale: 10)), kind: .audio,
            trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 19200),
          generation: generation))
      let expected = await session.observation().audioSamples
      await session.stop()
      let report = await next(stream)
      XCTAssertEqual(report?.trigger, .stopped)
      XCTAssertEqual(report?.samples.last?.audioSamples, UInt64(expected))
    }

    func testSourceReplacementDumpsOutgoingScopeBeforeReset() async throws {
      let (session, worker, output, backend) = try await fixture()
      let stream = await session.videoDiagnostics()
      let base = diagnosticUptime()
      for t in Int64(0)...4 {
        try await tick(
          session, worker, output, backend, time: t,
          uptime: base + UInt64(t) * 1_000_000_000)
      }
      let suspicion = await next(stream)
      _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/next"))))
      let outgoing = await next(stream)
      XCTAssertEqual(outgoing?.trigger, .sourceReplaced)
      XCTAssertEqual(outgoing?.scope, suspicion?.scope)
      XCTAssertEqual(outgoing?.samples.last?.audioSamples, suspicion?.samples.last?.audioSamples)
      XCTAssertNotNil(outgoing?.episode)
      await session.stop()
    }

    func testBlockedOutputActorDoesNotBlockDiagnosticTicks() async throws {
      let (session, worker, output, backend) = try await fixture()
      try await tick(session, worker, output, backend, time: 0, uptime: diagnosticUptime())
      let stream = await session.videoDiagnostics()
      let entered = DispatchSemaphore(value: 0)
      let release = DispatchSemaphore(value: 0)
      let armed = DiagnosticMailbox(true)
      await OutputActor.run {
        backend.onCurrentTime = {
          guard armed.load() else { return }
          armed.publish(false)
          entered.signal()
          _ = release.wait(timeout: .now() + 5)
        }
      }
      let pump = Task { await session.pump() }
      let reached = await withCheckedContinuation { (done: CheckedContinuation<Bool, Never>) in
        DispatchQueue.global().async {
          done.resume(returning: entered.wait(timeout: .now() + 2) == .success)
        }
      }
      XCTAssertTrue(reached)
      await session.videoDiagnosticTick(at: diagnosticUptime() + 3_100_000_000)
      release.signal()
      _ = await pump.value
      await OutputActor.run { backend.onCurrentTime = nil }
      let report = await next(stream)
      XCTAssertEqual(report?.trigger, .suspected(.outputObservationUnavailable))
      await session.stop()
    }

    func testIntentionalOutputTransitionOnlyProducesCheckpoints() async throws {
      let (session, _, _, _) = try await fixture()
      await session.pause()
      let stream = await session.videoDiagnostics()
      let base = diagnosticUptime()
      await session.videoDiagnosticTick(at: base)
      await session.videoDiagnosticTick(at: base + 31_000_000_000)
      let checkpoint = await next(stream)
      XCTAssertEqual(checkpoint?.trigger, .checkpoint)
      XCTAssertEqual(checkpoint?.samples.last?.eligibility, .paused)
      await session.stop()
    }
  }
#endif
