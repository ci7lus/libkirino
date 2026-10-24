// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingSeekPresentationTests: XCTestCase, @unchecked Sendable {
  func testPlayingSeekKeepsDisplayedPictureUntilReplacementDisplays() async throws {
    try await checkSeek(paused: false)
  }

  func testPausedSeekSubmitsReplacementWithoutResumingClock() async throws {
    try await checkSeek(paused: true)
  }

  func testSupersededSeekKeepsPictureAndStopReleasesIt() async throws {
    let workers = RecordingPresentationWorkers(
      (0..<3).map { _ in FakeMediaWorker(kinds: [.video]) })
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run { backend.displayedSample = a.sample }
    let first = Task { try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1)) }
    await waitUntil { workers.count == 2 }
    let second = Task { try await session.seek(toElapsed: PlaybackTime(value: 20, timescale: 1)) }
    await waitUntil { workers.count == 3 }
    do {
      _ = try await first.value
      XCTFail("superseded seek succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    let waiting = await session.observation()
    XCTAssertTrue(waiting.presentationFrozen)
    XCTAssertEqual(waiting.displayedWorkerGeneration, original)
    await session.stop()
    do {
      _ = try await second.value
      XCTFail("stopped seek succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertTrue(await output.frozenVideo == nil)
    inputAssertFalse(await session.observation().presentationFrozen)
  }

  func testSeekSupersededDuringFreezeRetainsOriginalPicture() async throws {
    let workers = RecordingPresentationWorkers(
      (0..<3).map { _ in FakeMediaWorker(kinds: [.video]) })
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run {
      backend.displayedSample = a.sample
      backend.holdReplacement = true
    }
    let first = Task { try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1)) }
    await waitUntil { await backend.replacing }
    let revision = await session.userOperationRevision
    let second = Task { try await session.seek(toElapsed: PlaybackTime(value: 20, timescale: 1)) }
    await waitUntil { await session.userOperationRevision > revision }
    await OutputActor.run {
      backend.holdReplacement = false
      backend.completeReplacement()
    }
    await waitUntil { workers.count >= 2 }
    do {
      _ = try await first.value
      XCTFail("superseded seek succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    let waiting = await session.observation()
    XCTAssertTrue(waiting.presentationFrozen)
    XCTAssertEqual(waiting.displayedWorkerGeneration, original)
    await session.stop()
    _ = try? await second.value
    inputAssertTrue(await output.frozenVideo == nil)
  }

  func testFailedRecordingSeekReleasesFrozenPresentation() async throws {
    let workers = RecordingPresentationWorkers([
      FakeMediaWorker(kinds: [.video]),
      FakeMediaWorker(kinds: [.video], startFailure: .unsupported),
    ])
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run { backend.displayedSample = a.sample }
    do {
      _ = try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1))
      XCTFail("failed seek succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    await waitUntil { await output.frozenVideo == nil }
    inputAssertFalse(await session.observation().presentationFrozen)
    await session.stop()
  }

  func testPauseAfterPlayingSeekStillReleasesCoverOnDisplay() async throws {
    try await checkSeek(paused: false, pauseAfterEnqueue: true)
  }

  func testPauseDuringFreezeUpdatesSeekIntentAndCanResume() async throws {
    let workers = RecordingPresentationWorkers(
      (0..<2).map { _ in FakeMediaWorker(kinds: [.video]) })
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run {
      backend.displayedSample = a.sample
      backend.holdReplacement = true
    }
    let seek = Task { try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1)) }
    await waitUntil { await backend.replacing }
    await session.pause()
    await OutputActor.run {
      backend.holdReplacement = false
      backend.completeReplacement()
    }
    await waitUntil { workers.count == 2 }
    let next = await session.generation
    await waitUntil { await session.videoSelectionSnapshot.availability == .available }
    let b = try Self.frame(generation: next, value: 180, pts: 10)
    let start = MediaSourceStamp(
      KirinoSourcePosition(), workerGeneration: next, nativeEpoch: b.nativeEpoch, trackRevision: 0,
      pts: PlaybackTime(value: 10, timescale: 1), duration: PlaybackTime(value: 1, timescale: 30))
    _ = await session.receive(.seekPrepared(.sample(start), generation: next))
    _ = await session.receive(.media(b, generation: next))
    _ = try await seek.value
    await waitUntil { await backend.videoPTS.count == 2 }
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await backend.rate, 0)
    await OutputActor.run { backend.displayedSample = b.sample }
    await waitUntil { await output.frozenVideo == nil }
    try await session.play()
    inputAssertEqual(await backend.rate, 1)
    let c = try Self.frame(generation: next, value: 120, pts: 11)
    _ = await session.receive(.media(c, generation: next))
    inputAssertEqual(await backend.videoPTS.count, 3)
    await session.stop()
  }

  func testReplacementReleasesCoverWithoutAnAppliedCaptionReceipt() async throws {
    let workers = RecordingPresentationWorkers(
      (0..<2).map { _ in FakeMediaWorker(kinds: [.video]) })
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    let entered = DispatchSemaphore(value: 0)
    let release = DispatchSemaphore(value: 0)
    let blocked = Task { @MainActor in Self.holdMainActor(entered: entered, release: release) }
    defer { release.signal() }
    let didEnter = await withCheckedContinuation { result in
      DispatchQueue.global().async {
        result.resume(returning: entered.wait(timeout: .now() + 1) == .success)
      }
    }
    XCTAssertTrue(didEnter)
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run { backend.displayedSample = a.sample }
    await session.pause()
    let seek = Task { try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1)) }
    await waitUntil { workers.count == 2 }
    guard case .unavailable(.captionUnobserved) = await output.frozenPresentation() else {
      release.signal()
      await blocked.value
      await session.stop()
      return XCTFail("test did not freeze an unobserved caption")
    }
    release.signal()
    await blocked.value
    let next = await session.generation
    await waitUntil { await session.videoSelectionSnapshot.availability == .available }
    let b = try Self.frame(generation: next, value: 180, pts: 10)
    let start = MediaSourceStamp(
      KirinoSourcePosition(), workerGeneration: next, nativeEpoch: b.nativeEpoch, trackRevision: 0,
      pts: PlaybackTime(value: 10, timescale: 1), duration: PlaybackTime(value: 1, timescale: 30))
    _ = await session.receive(.seekPrepared(.sample(start), generation: next))
    _ = await session.receive(.media(b, generation: next))
    _ = try await seek.value
    await waitUntil { await backend.videoPTS.count == 2 }
    await OutputActor.run { backend.displayedSample = b.sample }
    await waitUntil { await output.frozenVideo == nil }
    await session.stop()
  }

  private func checkSeek(paused: Bool, pauseAfterEnqueue: Bool = false) async throws {
    let workers = RecordingPresentationWorkers([
      FakeMediaWorker(kinds: [.video]), FakeMediaWorker(kinds: [.video]),
    ])
    let (output, backend) = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let original = await session.generation
    let a = try Self.frame(generation: original, value: 40, pts: 1)
    _ = await session.receive(.media(a, generation: original))
    try await session.play()
    await OutputActor.run { backend.displayedSample = a.sample }
    if paused { await session.pause() }
    let seek = Task { try await session.seek(toElapsed: PlaybackTime(value: 10, timescale: 1)) }
    await waitUntil { workers.count == 2 }
    let next = await session.generation
    await waitUntil { await session.videoSelectionSnapshot.availability == .available }
    let acquiring = await session.observation()
    XCTAssertTrue(acquiring.presentationFrozen)
    XCTAssertEqual(acquiring.displayedWorkerGeneration, original)
    inputAssertTrue(await output.frozenVideo != nil)
    inputAssertTrue(await OutputActor.run { backend.displayedSample != nil })
    let b = try Self.frame(generation: next, value: 180, pts: 10)
    let start = MediaSourceStamp(
      KirinoSourcePosition(), workerGeneration: next, nativeEpoch: 0, trackRevision: 0,
      pts: PlaybackTime(value: 10, timescale: 1), duration: PlaybackTime(value: 1, timescale: 30))
    _ = await session.receive(.seekPrepared(.sample(start), generation: next))
    _ = await session.receive(.media(b, generation: next))
    _ = try await seek.value
    await waitUntil { await backend.videoPTS.count == 2 }
    let queued = await session.observation()
    XCTAssertTrue(queued.presentationFrozen, "enqueue must not release the previous picture")
    XCTAssertEqual(queued.displayedWorkerGeneration, original)
    if paused {
      inputAssertEqual(await session.state, .paused)
      inputAssertEqual(await backend.rate, 0)
      inputAssertEqual(await backend.audioPTS.count, 0)
    }
    if pauseAfterEnqueue { await session.pause() }
    await OutputActor.run { backend.displayedSample = b.sample }
    await waitUntil { await output.frozenVideo == nil }
    inputAssertEqual(await session.observation().displayedWorkerGeneration, next)
    if paused || pauseAfterEnqueue { inputAssertEqual(await backend.rate, 0) }
    if paused {
      let c = try Self.frame(generation: next, value: 100, pts: 11)
      let laterEpoch = OwnedMedia(
        sample: c.sample, kind: c.kind, trackID: c.trackID,
        nativeEpoch: c.nativeEpoch + 1, formatID: c.formatID, bytes: c.bytes)
      _ = await session.receive(.media(laterEpoch, generation: next))
      let submitted = await backend.videoPTS.count
      XCTAssertEqual(submitted, 2, "a native epoch must not rearm the paused seek preview")
      inputAssertEqual(await backend.rate, 0)
    }
    await session.stop()
    inputAssertTrue(await output.frozenVideo == nil)
  }

  @MainActor private static func holdMainActor(
    entered: DispatchSemaphore, release: DispatchSemaphore
  ) {
    entered.signal()
    _ = release.wait(timeout: .now() + 3)
  }

  @OutputActor private static func output() -> (AppleOutput, FakeOutput) {
    let backend = FakeOutput()
    backend.autoComplete = true
    return (AppleOutput(backend: backend), backend)
  }

  private static func frame(generation: UInt64, value: UInt8, pts: Int64) throws -> OwnedMedia {
    let frame = try FrozenPresentationTests.frame(value: value, pts: pts)
    CVBufferSetAttachment(
      CMSampleBufferGetImageBuffer(frame.sample)!, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: generation)] as CFDictionary, .shouldPropagate)
    return OwnedMedia(
      sample: frame.sample, kind: .video, trackID: .fixture(100),
      nativeEpoch: frame.nativeEpoch, formatID: frame.formatID, bytes: frame.bytes)
  }

  private func waitUntil(_ condition: @escaping @Sendable () async -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      await Task.yield()
    }
    XCTFail("recording seek presentation did not reach the expected state")
  }
}

private final class RecordingPresentationWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private let workers: [FakeMediaWorker]
  private var index = 0
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  var count: Int { lock.withLock { index } }
  func next() -> FakeMediaWorker {
    lock.withLock {
      defer { index += 1 }
      return workers[index]
    }
  }
}
