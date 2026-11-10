// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackRecoveryEvidenceTests: XCTestCase, @unchecked Sendable {
  @OutputActor func testOutputCachePublishesTheFirstSampleOfEachScope() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    _ = await output.beginEpoch(at: .zero, epoch: 1, preservingFrozen: false)
    let sample = try SyntheticSamples.video(at: .zero)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 1), .accepted)
    XCTAssertEqual(output.recoveryCache.load()?.epoch, 1)

    _ = await output.beginEpoch(at: .zero, epoch: 2, preservingFrozen: false)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 2), .accepted)
    XCTAssertEqual(output.recoveryCache.load()?.epoch, 2)

    _ = await output.flushVideo(keepingClock: true, revision: 1)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 2, revision: 1), .accepted)
    XCTAssertEqual(output.recoveryCache.load()?.videoRevision, 1)
  }

  @OutputActor func testOutputCacheKeepsRefusalBeforeAutomaticFlush() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    _ = await output.beginEpoch(at: .zero, epoch: 1, preservingFrozen: false)
    let first = try SyntheticSamples.video(at: .zero)
    XCTAssertEqual(output.enqueueVideo(first, output: .normal, epoch: 1), .accepted)
    backend.currentTime = CMTime(value: 2, timescale: 1)
    backend.videoResult = .backpressure
    backend.normalVideoReadyOverride = false
    XCTAssertEqual(
      output.enqueueVideo(
        try SyntheticSamples.video(at: backend.currentTime),
        output: .normal, epoch: 1), .backpressure)
    let value = try XCTUnwrap(output.recoveryCache.load())
    XCTAssertFalse(value.ready)
    XCTAssertEqual(value.renderer, .available)
    XCTAssertEqual(value.enqueue, .backpressure)
    XCTAssertEqual(value.clockSeconds, 2)
    XCTAssertNotNil(value.lastAcceptedEnd)
    XCTAssertEqual(value.epoch, 1)
    XCTAssertGreaterThan(value.observedAt, 0)
    let deadline = ContinuousClock.now + .seconds(2)
    while backend.physicalFlushCount < 2, ContinuousClock.now < deadline { await Task.yield() }
    await Task.yield()
    backend.currentTime = CMTime(value: 3, timescale: 1)
    let updated = ContinuousClock.now + .seconds(2)
    while output.recoveryCache.load()?.clockSeconds != 3, ContinuousClock.now < updated {
      _ = output.enqueueVideo(
        try SyntheticSamples.video(at: backend.currentTime), output: .normal, epoch: 1)
      await Task.yield()
    }
    XCTAssertEqual(output.recoveryCache.load()?.clockSeconds, 3)
    XCTAssertEqual(output.recoveryCache.load()?.lastAcceptedEnd, value.lastAcceptedEnd)
  }

  func testOutgoingStateSurvivesFailedSuccessorAndClearsForNewSource() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let failures = Task { () -> PlaybackFailureReport? in
      for await event in await h.session.events() {
        if case .failure(let report) = event { return report }
      }
      return nil
    }
    try await h.session.play()
    let original = await h.session.generation
    await h.input.stopLivePlaybackForTesting()
    let deadline = ContinuousClock.now + .seconds(5)
    while await h.session.generation < original + 2, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    let generation = await h.session.generation
    XCTAssertEqual(generation, original + 2)
    _ = await h.session.receive(
      .failed(
        .failed(code: 8), generation: generation,
        diagnostic: .init(
          code: 8, recoverable: false, origin: .workerOpen,
          context: .init(generation: generation, inputFailure: .noMemory, openPhase: .inputOpen))))
    let value = await failures.value
    let report = try XCTUnwrap(value)
    let outgoing = try XCTUnwrap(report.recoveries.first)
    XCTAssertEqual(outgoing.generation, original)
    XCTAssertEqual(outgoing.input?.failure, .readerFellBehind)
    XCTAssertNil(outgoing.input?.failedWriteBytes, "the direct-stop drill did not overflow")
    XCTAssertEqual(outgoing.input?.capacity, 4 * 1024 * 1024)
    XCTAssertNotNil(outgoing.worker)
    XCTAssertEqual(report.diagnostic.context?.inputFailure, .noMemory)
    XCTAssertEqual(report.diagnostic.context?.openPhase, .inputOpen)
    XCTAssertEqual(report.recoveries.count, 1)

    let history = try await h.dvr.snapshot()
    let target = try XCTUnwrap(history.ranges.first?.begin)
    _ = try await h.session.playDVR(h.dvr, at: target)
    let reopened = await h.session.observation()
    XCTAssertEqual(
      reopened.diagnostics, report.recent.count,
      "the failed automatic reconnect must not replace the worker-open failure with a generic second failure"
    )
    let fresh = await h.session.generation
    let freshFailure = Task { () -> PlaybackFailureReport? in
      for await event in await h.session.events() {
        if case .failure(let value) = event, value.diagnostic.context?.generation == fresh {
          return value
        }
      }
      return nil
    }
    _ = await h.session.receive(.failed(.failed(code: 8), generation: fresh))
    let freshValue = await freshFailure.value
    XCTAssertEqual(try XCTUnwrap(freshValue).recoveries, [])
  }
}
