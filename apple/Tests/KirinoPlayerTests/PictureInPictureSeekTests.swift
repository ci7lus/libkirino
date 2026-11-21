// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

@MainActor final class PictureInPictureSeekTests: XCTestCase {}

private final class PictureInPictureSnapshotGate: @unchecked Sendable {
  private let condition = NSCondition()
  private var released = false
  let entered: XCTestExpectation
  init(_ entered: XCTestExpectation) { self.entered = entered }
  func wait() {
    condition.lock()
    entered.fulfill()
    while !released { condition.wait() }
    condition.unlock()
  }
  func release() {
    condition.lock()
    released = true
    condition.broadcast()
    condition.unlock()
  }
}

extension PictureInPictureSeekTests {
  func testSnapshotAcrossSameSourceSeekDoesNotReportSourceRemoved() async throws {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { FakeMediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    let initial = await session.pictureInPicturePlaybackSnapshot()
    let gate = PictureInPictureSnapshotGate(expectation(description: "snapshot reads clock"))
    defer { gate.release() }
    await OutputActor.run {
      backend.onCurrentTime = {
        backend.onCurrentTime = nil
        gate.wait()
      }
    }
    let snapshot = Task { await session.pictureInPicturePlaybackSnapshot() }
    await fulfillment(of: [gate.entered], timeout: 1)
    let seek = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
    }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.state != .preparing, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await session.state, .preparing)
    gate.release()
    let observed = await snapshot.value
    XCTAssertTrue(observed.hasSource, "A same-source seek must not terminate PiP")
    XCTAssertEqual(observed.sourceIncarnation, initial.sourceIncarnation)
    XCTAssertFalse(observed.coherent)
    inputAssertTrue(await session.pictureInPicturePlaybackSnapshot().coherent)
    await session.stop()
    _ = try? await seek.value
    let stopped = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertFalse(stopped.hasSource, "Stopping playback must still terminate PiP")
  }
}

extension PictureInPictureSeekTests {
  func testPreparingSeekRetainsPlayableRangeAndIntent() async throws {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let kinds: [PlaybackTrack.Kind] = [.video, .audio, .video, .audio]
    let reopened = FakeMediaWorker(kinds: kinds)
    let started = expectation(description: "seek worker opens")
    reopened.onStart = { started.fulfill() }
    let workers = PictureInPictureWorkers([FakeMediaWorker(kinds: kinds), reopened])
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    let known = SeekTimeRange(
      evidence: .containerTiming,
      start: PlaybackTime(value: 10, timescale: 1),
      end: PlaybackTime(value: 100, timescale: 1))
    let capabilities = InputCapabilitySnapshot(
      sourceID: catalog.sourceID, revision: 2, finite: true, reopenable: true,
      byteLength: catalog.capabilities.byteLength, byteSeek: .available, timeSeek: .available,
      knownTimeRange: known, identityEvidence: catalog.capabilities.identityEvidence,
      evidence: catalog.capabilities.evidence, recordingTime: catalog.capabilities.recordingTime)
    _ = await session.receive(.capabilities(capabilities, generation: await session.generation))
    await OutputActor.run { backend.currentTime = CMTime(value: 20, timescale: 1) }
    try await session.play()
    let initial = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertTrue(initial.range.isValid)
    XCTAssertFalse(initial.paused)
    await OutputActor.run { backend.autoComplete = false }
    let seek = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 15, timescale: 1), mode: .exact)
    }
    inputAssertTrue(await backend.waitForFlush())
    let preparing = await session.pictureInPicturePlaybackSnapshot()
    inputAssertEqual(await session.state, .preparing)
    XCTAssertTrue(preparing.hasSource)
    XCTAssertFalse(preparing.ended)
    XCTAssertEqual(preparing.range, initial.range, "Seeking does not remove playable content")
    XCTAssertFalse(preparing.paused, "Seeking preserves the user's playing intent")
    await OutputActor.run {
      backend.autoComplete = true
      backend.completeFlush()
    }
    await fulfillment(of: [started], timeout: 1)
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.videoSelectionSnapshot.availability == .pending,
      ContinuousClock.now < deadline
    { await Task.yield() }
    let reopenedSnapshot = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertEqual(reopenedSnapshot.range, initial.range)
    XCTAssertEqual(reopened.latestAudioSelection?.position.cmTime, CMTime(value: 15, timescale: 1))
    XCTAssertEqual(reopened.latestVideoSelection?.position.cmTime, CMTime(value: 15, timescale: 1))
    inputAssertEqual(await backend.currentTime, CMTime(value: 20, timescale: 1))
    try await session.selectAudio(.specified(.fixture(103)))
    XCTAssertEqual(reopened.latestAudioSelection?.position.cmTime, CMTime(value: 15, timescale: 1))
    try await session.selectVideo(.specified(.fixture(102)))
    XCTAssertEqual(reopened.latestVideoSelection?.position.cmTime, CMTime(value: 15, timescale: 1))
    await session.pause()
    inputAssertTrue(await session.pictureInPicturePlaybackSnapshot().paused)
    try await session.selectVideo(.disabled)
    inputAssertFalse(await session.pictureInPicturePlaybackSnapshot().range.isValid)
    await session.stop()
    _ = try? await seek.value
  }
}

private final class PictureInPictureWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [any MediaWorking]
  init(_ workers: [any MediaWorking]) { self.workers = workers }
  func next() -> any MediaWorking { lock.withLock { workers.removeFirst() } }
}

extension PictureInPictureSeekTests {
  private func skippingSession(
    audioResult: EnqueueResult = .accepted, timeSeek: CapabilityAvailability = .available
  ) async throws -> (PlaybackSession, FakeOutput, PictureInPicturePlaybackSnapshot, FakeMediaWorker)
  {
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.audioResult = audioResult
    }
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 5, timescale: 1)),
      kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    let reopened = FakeMediaWorker(kinds: [.audio], firstMedia: audio)
    let workers = PictureInPictureWorkers([FakeMediaWorker(kinds: [.audio]), reopened])
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture.ts"))))
    var time = KirinoRecordingTimeInfo()
    time.source.value = catalog.sourceID.value
    time.duration = .init(value: 30, timescale: 1, epoch: 0, valid: true)
    time.confidence = KIRINO_DURATION_ESTIMATED
    time.observed_start = .init(value: 0, timescale: 1, epoch: 0, valid: true)
    time.origin_observed = true
    let capabilities = InputCapabilitySnapshot(
      sourceID: catalog.sourceID, revision: 2, finite: true, reopenable: true,
      byteLength: catalog.capabilities.byteLength, byteSeek: .available, timeSeek: timeSeek,
      knownTimeRange: SeekTimeRange(
        evidence: .containerTiming, start: PlaybackTime(value: 0, timescale: 1),
        end: PlaybackTime(value: 30, timescale: 1)),
      identityEvidence: catalog.capabilities.identityEvidence,
      evidence: catalog.capabilities.evidence, recordingTime: RecordingTimeInformation(time))
    _ = await session.receive(.capabilities(capabilities, generation: await session.generation))
    try await session.play()
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    return (session, backend, snapshot, reopened)
  }
  func testPiPSkipRoutesToTheSelectedSeekMode() async throws {
    for mode in [RecordingSeekMode.approximate, .exact] {
      let (session, _, snapshot, worker) = try await skippingSession(
        timeSeek: mode == .exact ? .available : .unavailable)
      let target = PlaybackTime(value: 5, timescale: 1)
      if mode == .approximate {
        let unsupported = await session.pictureInPictureSkip(
          target.cmTime,
          sourceIncarnation: snapshot.sourceIncarnation,
          capabilityRevision: snapshot.capabilityRevision,
          seekMode: .exact)
        XCTAssertNil(unsupported)
        XCTAssertNil(worker.startedSeek)
      }
      let receipt = await session.pictureInPictureSkip(
        target.cmTime,
        sourceIncarnation: snapshot.sourceIncarnation,
        capabilityRevision: snapshot.capabilityRevision,
        seekMode: mode)
      XCTAssertNotNil(receipt)
      if mode == .approximate {
        guard case .byteOffset = worker.startedSeek else {
          XCTFail("Expected a single byte seek, got \(String(describing: worker.startedSeek))")
          await session.stop()
          continue
        }
      } else {
        guard case .mediaTime(let time) = worker.startedSeek else {
          XCTFail("Expected a time lookup, got \(String(describing: worker.startedSeek))")
          await session.stop()
          continue
        }
        XCTAssertEqual(CMTimeCompare(time.cmTime, target.cmTime), 0)
      }
      await session.stop()
    }
  }
  func testSkipCompletionReflectsPlaybackClockAndRate() async throws {
    let (session, backend, snapshot, _) = try await skippingSession()
    let gate = PictureInPictureSnapshotGate(expectation(description: "seek submits audio"))
    defer { gate.release() }
    await OutputActor.run { backend.onAudioSample = { _ in gate.wait() } }
    var returned = false
    let skipping = Task {
      let result = await session.pictureInPictureSkip(
        CMTime(value: 5, timescale: 1), sourceIncarnation: snapshot.sourceIncarnation,
        capabilityRevision: snapshot.capabilityRevision)
      returned = true
      return result
    }
    await fulfillment(of: [gate.entered], timeout: 1)
    try await Task.sleep(for: .milliseconds(30))
    XCTAssertFalse(returned, "PiP completion must wait for the output clock to settle")
    gate.release()
    let completed = await skipping.value
    XCTAssertNotNil(completed)
    inputAssertEqual(await backend.currentTime, CMTime(value: 5, timescale: 1))
    let rate = await backend.rate
    XCTAssertEqual(rate, 1, "PiP completion must see the restored playback rate")
    await session.stop()
  }
}

extension PictureInPictureSeekTests {
  func testSkipBackpressureCompletesWithoutWaitingForRendererCapacity() async throws {
    let (session, backend, snapshot, _) = try await skippingSession(audioResult: .backpressure)
    let finished = expectation(description: "backpressured skip completes")
    let skipping = Task {
      let result = await session.pictureInPictureSkip(
        CMTime(value: 5, timescale: 1), sourceIncarnation: snapshot.sourceIncarnation,
        capabilityRevision: snapshot.capabilityRevision)
      finished.fulfill()
      return result
    }
    await fulfillment(of: [finished], timeout: 1)
    inputAssertTrue(await skipping.value != nil)
    inputAssertEqual(await backend.currentTime, CMTime(value: 5, timescale: 1))
    inputAssertEqual(await backend.rate, 0)
    await session.stop()
  }

  func testStopAndSupersedingSeekCancelCompletionWhileOutputIsHeld() async throws {
    for supersede in [false, true] {
      let (session, backend, snapshot, _) = try await skippingSession()
      let gate = PictureInPictureSnapshotGate(expectation(description: "seek output held"))
      defer { gate.release() }
      await OutputActor.run { backend.onAudioSample = { _ in gate.wait() } }
      let cancelled = expectation(description: "held seek cancelled")
      let skipping = Task {
        let result = await session.pictureInPictureSkip(
          CMTime(value: 5, timescale: 1), sourceIncarnation: snapshot.sourceIncarnation,
          capabilityRevision: snapshot.capabilityRevision)
        cancelled.fulfill()
        return result
      }
      await fulfillment(of: [gate.entered], timeout: 1)
      let replacement = Task {
        if supersede {
          _ = try? await session.seek(toElapsed: PlaybackTime(value: 8, timescale: 1), mode: .exact)
        } else {
          await session.stop()
        }
      }
      await fulfillment(of: [cancelled], timeout: 1)
      inputAssertTrue(await skipping.value == nil)
      let stopping = Task { await session.stop() }
      let deadline = ContinuousClock.now + .seconds(1)
      while await session.state != .idle, ContinuousClock.now < deadline { await Task.yield() }
      inputAssertEqual(await session.state, .idle)
      gate.release()
      await replacement.value
      await stopping.value
    }
  }

  func testPauseDuringSeekOutputKeepsSuccessfulCompletionPaused() async throws {
    let (session, backend, snapshot, _) = try await skippingSession()
    let gate = PictureInPictureSnapshotGate(expectation(description: "seek output held for pause"))
    defer { gate.release() }
    await OutputActor.run { backend.onAudioSample = { _ in gate.wait() } }
    let skipping = Task {
      await session.pictureInPictureSkip(
        CMTime(value: 5, timescale: 1), sourceIncarnation: snapshot.sourceIncarnation,
        capabilityRevision: snapshot.capabilityRevision)
    }
    await fulfillment(of: [gate.entered], timeout: 1)
    let pausing = Task { await session.pause() }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.state != .paused, ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await session.state, .paused)
    gate.release()
    await pausing.value
    inputAssertTrue(await skipping.value != nil)
    inputAssertEqual(await backend.rate, 0)
    inputAssertTrue(await session.pictureInPicturePlaybackSnapshot().paused)
    await session.stop()
  }

  func testOutputFailurePreservesSeekFailureWhileCompletionIsPending() async throws {
    let (session, backend, _, _) = try await skippingSession()
    let gate = PictureInPictureSnapshotGate(
      expectation(description: "seek output held for failure"))
    defer { gate.release() }
    await OutputActor.run { backend.onAudioSample = { _ in gate.wait() } }
    let finished = expectation(description: "held seek fails")
    let seeking = Task {
      do {
        _ = try await session.seek(toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
        XCTFail("Failed output completed seek successfully")
      } catch { XCTAssertEqual(error as? PlaybackFailure, .limit) }
      finished.fulfill()
    }
    await fulfillment(of: [gate.entered], timeout: 1)
    _ = await session.receive(.failed(.limit, generation: await session.generation))
    await fulfillment(of: [finished], timeout: 1)
    gate.release()
    await seeking.value
    await session.stop()
  }
}

extension PictureInPictureSeekTests {
  private func barrierSnapshot(
    source: UInt64 = 1, generation: UInt64 = 2, epoch: UInt64 = 3,
    rate: Double = 1, coherent: Bool = true, hasSource: Bool = true,
    failure: PictureInPictureFailure? = nil
  ) -> PictureInPicturePlaybackSnapshot {
    PictureInPicturePlaybackSnapshot(
      sourceIncarnation: source, generation: generation, epoch: epoch, effectiveRate: rate,
      paused: rate == 0, ended: false, range: .invalid, capabilityRevision: 1, failure: failure,
      coherent: coherent, hasSource: hasSource, submittedVideo: true, observedVideo: true)
  }
  func testNativeSkipCompletionWaitsForActualTimebaseRate() async throws {
    var rate = 0.0
    var completed: Bool?
    let inspected = expectation(description: "actual native clock inspected")
    var firstInspection = true
    let completion = PictureInPictureCompletion { completed = $0 }
    let task = Task {
      await PictureInPictureSeekBarrier.complete(
        PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
        completion: completion, isCurrent: { true },
        snapshot: { self.barrierSnapshot() },
        actualRate: {
          if firstInspection {
            firstInspection = false
            inspected.fulfill()
          }
          return rate
        })
    }
    await fulfillment(of: [inspected], timeout: 1)
    XCTAssertNil(completed, "Requested rate alone must not finish the AVKit callback")
    rate = 1
    await task.value
    XCTAssertEqual(completed, true)
  }
}

extension PictureInPictureSeekTests {
  func testNativeSkipBarrierUsesLatestPausedIntent() async throws {
    var paused = false
    var completed: Bool?
    let completion = PictureInPictureCompletion { completed = $0 }
    let task = Task {
      await PictureInPictureSeekBarrier.complete(
        PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
        completion: completion, isCurrent: { true },
        snapshot: { self.barrierSnapshot(rate: paused ? 0 : 1) }, actualRate: { 0 })
    }
    try await Task.sleep(for: .milliseconds(40))
    XCTAssertNil(completed)
    paused = true
    await task.value
    XCTAssertEqual(completed, true)
  }
  func testNativeSkipBarrierRejectsChangedSourceGenerationAndEpoch() async {
    let snapshots = [
      barrierSnapshot(source: 4), barrierSnapshot(generation: 4),
      barrierSnapshot(epoch: 4), barrierSnapshot(hasSource: false),
      barrierSnapshot(failure: .resourceLimit),
    ]
    for snapshot in snapshots {
      var completed: Bool?
      let completion = PictureInPictureCompletion { completed = $0 }
      await PictureInPictureSeekBarrier.complete(
        PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
        completion: completion, isCurrent: { true }, snapshot: { snapshot }, actualRate: { 1 })
      XCTAssertEqual(completed, false)
    }
  }
  func testNativeSkipBarrierRetriesIncoherentSnapshot() async throws {
    var coherent = false
    var completed: Bool?
    let completion = PictureInPictureCompletion { completed = $0 }
    let task = Task {
      await PictureInPictureSeekBarrier.complete(
        PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
        completion: completion, isCurrent: { true },
        snapshot: { self.barrierSnapshot(coherent: coherent) }, actualRate: { 1 })
    }
    try await Task.sleep(for: .milliseconds(40))
    XCTAssertNil(completed)
    coherent = true
    await task.value
    XCTAssertEqual(completed, true)
  }
  func testNativeSkipBarrierDeadlineAndCancellationFinishOnce() async throws {
    for reason in ["timeout", "invalidation", "task", "completion"] {
      var current = true
      var results: [Bool] = []
      var queries = 0
      let completion = PictureInPictureCompletion(timeout: .milliseconds(100)) {
        results.append($0)
      }
      let task = Task {
        await PictureInPictureSeekBarrier.complete(
          PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
          completion: completion, isCurrent: { current },
          snapshot: {
            queries += 1
            return self.barrierSnapshot()
          }, actualRate: { 0 })
      }
      try await Task.sleep(for: .milliseconds(40))
      XCTAssertTrue(results.isEmpty)
      switch reason {
      case "invalidation": current = false
      case "task": task.cancel()
      case "completion": completion.finish(false)
      default: break
      }
      await task.value
      XCTAssertEqual(results, [false])
      XCTAssertFalse(completion.isPending)
      let finalQueries = queries
      try await Task.sleep(for: .milliseconds(30))
      XCTAssertEqual(queries, finalQueries)
    }
  }
}

extension PictureInPictureSeekTests {
  func testNativeSkipBarrierRechecksValidityAfterSnapshotSuspension() async {
    for expireCompletion in [false, true] {
      let entered = expectation(description: "snapshot suspended")
      var resume: CheckedContinuation<Void, Never>?
      var current = true
      var results: [Bool] = []
      let completion = PictureInPictureCompletion { results.append($0) }
      let task = Task {
        await PictureInPictureSeekBarrier.complete(
          PictureInPictureSeekReceipt(sourceIncarnation: 1, generation: 2, epoch: 3),
          completion: completion, isCurrent: { current },
          snapshot: {
            await withCheckedContinuation {
              resume = $0
              entered.fulfill()
            }
            return self.barrierSnapshot()
          }, actualRate: { 1 })
      }
      await fulfillment(of: [entered], timeout: 1)
      if expireCompletion { completion.finish(false) } else { current = false }
      resume?.resume()
      await task.value
      XCTAssertEqual(results, [false])
    }
  }
}
