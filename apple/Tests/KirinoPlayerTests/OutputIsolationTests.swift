// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

final class OutputIsolationTests: XCTestCase, @unchecked Sendable {
  func testCaptionScopeChangeReplacesPendingPresentWithClear() async {
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { $0.apply(to: overlay) }
    let original = CaptionScope(generation: 1, revision: 0)
    let firstTime = PlaybackTime(value: 1, timescale: 1, epoch: 1)
    mailbox.update(original)
    mailbox.present(nil, at: firstTime, scope: original)
    await waitUntil { await overlay.position == firstTime }
    let initialPosition = await overlay.position
    XCTAssertEqual(initialPosition, firstTime, "current-scope presentation was not delivered")

    let probe = AudioSupplyProbe(expectedCount: 0)
    let mainWork = Task { @MainActor in probe.holdMainActor() }
    let held = await signaled(probe.mainActorHeld, within: 1)
    XCTAssertTrue(held)
    for index in 2..<100 {
      mailbox.present(
        nil, at: PlaybackTime(value: Int64(index), timescale: 1, epoch: 1), scope: original)
    }
    let replacement = CaptionScope(generation: 1, revision: 1)
    mailbox.update(replacement)
    mailbox.present(nil, at: firstTime, scope: original)
    probe.releaseMainActor.signal()
    await mainWork.value
    await waitUntil { await overlay.position == nil }
    let finalPosition = await overlay.position
    let finalGeneration = await overlay.generation
    XCTAssertNil(finalPosition, "an old pending caption replaced the new scope's clear")
    XCTAssertEqual(finalGeneration, replacement.generation)
    mailbox.present(nil, at: firstTime, scope: replacement)
    await waitUntil { await overlay.position == firstTime }
    let replacementPosition = await overlay.position
    XCTAssertEqual(replacementPosition, firstTime)
  }

  func testCaptionResetPostingDoesNotWaitForUIApplication() async {
    let overlay = CaptionOverlay()
    let probe = AudioSupplyProbe(expectedCount: 0)
    let mailbox = CaptionPresentationMailbox { command in
      if case .present = command { probe.holdMainActor() }
      command.apply(to: overlay)
    }
    let original = CaptionScope(generation: 1, revision: 0)
    let replacement = CaptionScope(generation: 2, revision: 0)
    let time = PlaybackTime(value: 1, timescale: 1, epoch: 1)
    mailbox.update(original)
    mailbox.present(nil, at: time, scope: original)
    let held = await signaled(probe.mainActorHeld, within: 1)
    XCTAssertTrue(held, "the caption application never occupied MainActor")
    let posted = DispatchSemaphore(value: 0)
    let reset = Task.detached {
      mailbox.update(replacement)
      mailbox.present(nil, at: time, scope: original)
      posted.signal()
    }
    let progressed = await signaled(posted, within: 0.4)
    probe.releaseMainActor.signal()
    await reset.value
    await waitUntil { await overlay.generation == replacement.generation }
    let position = await overlay.position
    let generation = await overlay.generation
    XCTAssertTrue(progressed, "posting a caption reset waited for UI application")
    XCTAssertNil(position, "an old presentation replaced the new scope's clear")
    XCTAssertEqual(generation, replacement.generation)
  }

  func testPauseAndStopCompleteWhileMainActorHasPendingCaptionClear() async throws {
    let probe = AudioSupplyProbe(expectedCount: 1)
    let (output, backend) = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return (AppleOutput(backend: backend), backend)
    }
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(), kind: .audio, trackID: .fixture(100),
          nativeEpoch: 0, formatID: 1, bytes: 19200), generation: generation))
    try await session.play()

    let mainWork = Task { @MainActor in probe.holdMainActor() }
    let held = await signaled(probe.mainActorHeld, within: 1)
    XCTAssertTrue(held)
    let completed = DispatchSemaphore(value: 0)
    let controls = Task {
      await session.setCaptionsVisible(false)
      await session.pause()
      let paused = await session.state == .paused
      let pausedClock = await OutputActor.run { backend.rate == 0 }
      await session.stop()
      let idle = await session.state == .idle
      let flushed = await OutputActor.run { backend.rate == 0 && !backend.isFlushing }
      completed.signal()
      return paused && pausedClock && idle && flushed
    }
    let progressed = await signaled(completed, within: 0.4)
    probe.releaseMainActor.signal()
    await mainWork.value
    let controlled = await controls.value
    XCTAssertTrue(
      progressed, "caption clear prevented pause and stop while MainActor was occupied")
    XCTAssertTrue(controlled, "pause or the physical stop flush did not complete")
    let state = await session.state
    XCTAssertEqual(state, .idle)
    let time = await output.currentTime
    XCTAssertEqual(time, .zero)
  }

  func testAudioSupplyContinuesWhileMainActorIsBusy() async throws {
    let probe = AudioSupplyProbe(expectedCount: 4)
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onAudioAccepted = { probe.acceptAudio() }
      return AppleOutput(backend: backend)
    }
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let samples = try (0..<4).map { index in
      OwnedMedia(
        sample: try SyntheticSamples.audio(at: CMTime(value: Int64(index), timescale: 10)),
        kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 19200)
    }
    _ = await session.receive(.media(samples[0], generation: generation))
    try await session.play()
    let started = await signaled(probe.firstAudio, within: 1)
    XCTAssertTrue(started, "the initial audio sample never reached the output")
    guard started else {
      await session.stop()
      return
    }

    let mainWork = Task { @MainActor in probe.holdMainActor() }
    let held = await signaled(probe.mainActorHeld, within: 1)
    XCTAssertTrue(held, "the test never occupied MainActor")
    guard held else {
      probe.releaseMainActor.signal()
      await mainWork.value
      await session.stop()
      return
    }
    DispatchQueue.global().async {
      for sample in samples.dropFirst() {
        guard worker.events.send(.media(sample, generation: generation)) else { return }
      }
      probe.producerCompleted()
    }
    let supplied = await signaled(probe.supplyCompletedWhileMainActorHeld, within: 0.4)
    probe.releaseMainActor.signal()
    await mainWork.value
    await session.stop()
    XCTAssertTrue(
      supplied,
      "audio output and worker acknowledgment stopped while MainActor was occupied")
  }

  private func waitUntil(_ condition: @escaping @Sendable () async -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      await Task.yield()
    }
    XCTFail("caption presentation did not reach the expected state")
  }

  private func signaled(_ signal: DispatchSemaphore, within seconds: Double) async -> Bool {
    await withCheckedContinuation { completion in
      DispatchQueue.global().async {
        completion.resume(returning: signal.wait(timeout: .now() + seconds) == .success)
      }
    }
  }
}

private final class AudioSupplyProbe: @unchecked Sendable {
  let firstAudio = DispatchSemaphore(value: 0)
  let mainActorHeld = DispatchSemaphore(value: 0)
  let releaseMainActor = DispatchSemaphore(value: 0)
  let supplyCompletedWhileMainActorHeld = DispatchSemaphore(value: 0)
  private let lock = NSLock()
  private let expectedCount: Int
  private var acceptedCount = 0
  private var mainActorIsHeld = false

  init(expectedCount: Int) { self.expectedCount = expectedCount }

  func acceptAudio() {
    let first = lock.withLock {
      acceptedCount += 1
      return acceptedCount == 1
    }
    if first { firstAudio.signal() }
  }

  func producerCompleted() {
    let progressed = lock.withLock { mainActorIsHeld && acceptedCount == expectedCount }
    if progressed { supplyCompletedWhileMainActorHeld.signal() }
  }

  @MainActor func holdMainActor() {
    lock.withLock { mainActorIsHeld = true }
    mainActorHeld.signal()
    _ = releaseMainActor.wait(timeout: .now() + .milliseconds(600))
    lock.withLock { mainActorIsHeld = false }
  }
}
