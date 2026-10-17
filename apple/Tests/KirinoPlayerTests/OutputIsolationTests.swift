// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

final class OutputIsolationTests: XCTestCase, @unchecked Sendable {
  func testPauseAndStopCompleteWhileMainActorHasPendingCaptionClear() async throws {
    let probe = AudioSupplyProbe(expectedCount: 1)
    let output = await MainActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(), kind: .audio, trackID: 100,
          nativeEpoch: 0, formatID: 1, bytes: 19200), generation: generation))
    try await session.play()

    let mainWork = Task { @MainActor in probe.holdMainActor() }
    let held = await signaled(probe.mainActorHeld, within: 1)
    XCTAssertTrue(held)
    let completed = DispatchSemaphore(value: 0)
    let controls = Task {
      await session.setCaptionsVisible(false)
      await session.pause()
      await session.stop()
      completed.signal()
    }
    let progressed = await signaled(completed, within: 0.4)
    probe.releaseMainActor.signal()
    await mainWork.value
    await controls.value
    XCTAssertTrue(progressed, "caption clear prevented pause and stop while MainActor was occupied")
    let state = await session.state
    XCTAssertEqual(state, .idle)
    let time = await output.currentTime
    XCTAssertEqual(time, .zero)
  }

  func testAudioSupplyContinuesWhileMainActorIsBusy() async throws {
    let probe = AudioSupplyProbe(expectedCount: 4)
    let output = await MainActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onAudioAccepted = { probe.acceptAudio() }
      return AppleOutput(backend: backend)
    }
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let generation = await session.generation
    let samples = try (0..<4).map { index in
      OwnedMedia(
        sample: try SyntheticSamples.audio(at: CMTime(value: Int64(index), timescale: 10)),
        kind: .audio, trackID: 100, nativeEpoch: 0, formatID: 1, bytes: 19200)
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
