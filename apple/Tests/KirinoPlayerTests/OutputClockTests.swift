// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import XCTest

@testable import KirinoPlayer

@OutputActor final class OutputClockTests: XCTestCase {
  func testBothOutputsBlockedUntilFlushCompletes() async throws {
    let fake = FakeOutput()
    let output = AppleOutput(backend: fake)
    let audio = try SyntheticSamples.audio()
    let video = try SyntheticSamples.video()
    let job = Task { await output.flush(at: CMTime(value: 3, timescale: 1), epoch: 2) }
    let started = await fake.waitForFlush()
    XCTAssertTrue(started, "output never requested the physical flush")
    guard started else {
      job.cancel()
      return
    }
    XCTAssertEqual(output.enqueueAudio(audio, epoch: 2), .backpressure)
    XCTAssertEqual(output.enqueueVideo(video, output: .normal, epoch: 2), .backpressure)
    fake.completeFlush()
    _ = await job.value
    XCTAssertEqual(output.audioEpoch, output.videoEpoch)
    XCTAssertEqual(output.audioEpoch, 2)
    XCTAssertEqual(output.enqueueAudio(audio, epoch: 2), .accepted)
    XCTAssertEqual(output.enqueueVideo(video, output: .normal, epoch: 2), .accepted)
    XCTAssertEqual(output.enqueueAudio(audio, epoch: 0), .stale)
    XCTAssertEqual(output.enqueueVideo(video, output: .normal, epoch: 0), .stale)
  }
  func testFailedFlushNeverAcceptsNewSamples() async throws {
    let fake = FakeOutput()
    let controlled = AppleOutput(backend: fake)
    let sample = try SyntheticSamples.video()
    let job = Task { await controlled.flush(at: .zero, epoch: 1) }
    let started = await fake.waitForFlush()
    XCTAssertTrue(started)
    guard started else {
      job.cancel()
      return
    }
    fake.completeFlush(false)
    _ = await job.value
    XCTAssertEqual(controlled.enqueueVideo(sample, output: .normal, epoch: 1), .failed)
  }
  func testAutomaticFlushStopsCommonClockAndBlocksBoth() async throws {
    let fake = FakeOutput()
    fake.autoComplete = true
    let output = AppleOutput(backend: fake)
    await output.flush(at: .zero, epoch: 0)
    output.setRate(1, at: .zero)
    fake.onEvent?(.automaticFlush(at: CMTime(value: 2, timescale: 1)))
    let audio = try SyntheticSamples.audio()
    let video = try SyntheticSamples.video()
    XCTAssertEqual(fake.rate, 0)
    XCTAssertEqual(output.enqueueAudio(audio, epoch: 0), .backpressure)
    XCTAssertEqual(output.enqueueVideo(video, output: .normal, epoch: 0), .backpressure)
  }
  func testRealAppleRendererBypassesPitchCorrectionAtUnityRate() async {
    let surface = await VideoSurface()
    let driver = AppleRendererBackend(video: surface.renderer)
    XCTAssertEqual(driver.audio.audioTimePitchAlgorithm, .varispeed)
    let transitions: [(rate: Double, algorithm: AVAudioTimePitchAlgorithm)] = [
      (1, .varispeed),
      (1, .varispeed),
      (0, .varispeed),
      (0.5, .spectral),
      (0, .spectral),
      (1.5, .spectral),
      (2, .spectral),
      (1, .varispeed),
      (1, .varispeed),
      (0, .varispeed),
    ]
    for transition in transitions {
      driver.setRate(transition.rate, at: .invalid)
      XCTAssertEqual(
        driver.audio.audioTimePitchAlgorithm, transition.algorithm,
        "pitch algorithm after setting rate to \(transition.rate)")
    }
  }
  func testPausedRendererMutesOutputAndPreservesUserIntent() async {
    let surface = await VideoSurface()
    let driver = AppleRendererBackend(video: surface.renderer)
    driver.setVolume(0.75, muted: false)
    XCTAssertTrue(driver.audio.isMuted)
    driver.setRate(1, at: .invalid)
    XCTAssertFalse(driver.audio.isMuted)
    driver.setRate(0, at: .invalid)
    XCTAssertTrue(driver.audio.isMuted)
    driver.setVolume(0.5, muted: false)
    XCTAssertTrue(driver.audio.isMuted)
    driver.setRate(1, at: .invalid)
    XCTAssertFalse(driver.audio.isMuted)
    XCTAssertEqual(driver.audio.volume, 1)
    driver.setVolume(0.25, muted: true)
    driver.setRate(0, at: .invalid)
    driver.setRate(1, at: .invalid)
    XCTAssertTrue(driver.audio.isMuted)
    XCTAssertEqual(driver.audio.volume, 1)
  }
  func testRealAppleClockPausesAndReanchors() async throws {
    let surface = await VideoSurface()
    let driver = AppleRendererBackend(video: surface.renderer)
    let output = AppleOutput(backend: driver)
    output.setVolume(0, muted: true)
    await output.flush(at: .zero, epoch: 0)
    XCTAssertEqual(driver.synchronizer.renderers.count, 2)
    XCTAssertEqual(driver.audio.audioTimePitchAlgorithm, .varispeed)
    XCTAssertEqual(
      output.enqueueAudio(try SyntheticSamples.audio(frames: 96000), epoch: 0), .accepted)
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 0), .accepted)
    output.setRate(1, at: .zero)
    let deadline = ContinuousClock.now + .seconds(2)
    while CMTimeGetSeconds(output.currentTime) < 0.02 && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    XCTAssertGreaterThan(CMTimeGetSeconds(output.currentTime), 0.02)
    output.setRate(0, at: .invalid)
    try await Task.sleep(for: .milliseconds(30))
    let stopped = output.currentTime
    try await Task.sleep(for: .milliseconds(80))
    XCTAssertLessThan(abs(CMTimeGetSeconds(CMTimeSubtract(output.currentTime, stopped))), 0.001)
    await output.flush(at: CMTime(value: 5, timescale: 1), epoch: 3)
    XCTAssertEqual(output.audioEpoch, 3)
    XCTAssertEqual(output.videoEpoch, 3)
    XCTAssertLessThan(abs(CMTimeGetSeconds(output.currentTime) - 5), 0.00001)
  }

  func testRouteChangeDuringFlushCannotBeClearedByOldCompletion() async throws {
    let fake = FakeOutput()
    let output = AppleOutput(backend: fake)
    let job = Task { await output.flush(at: .zero, epoch: 4) }
    let started = await fake.waitForFlush()
    XCTAssertTrue(started)
    guard started else {
      job.cancel()
      return
    }
    fake.onEvent?(.routeChanged)
    fake.completeFlush()
    _ = await job.value
    XCTAssertEqual(
      output.enqueueVideo(try SyntheticSamples.video(), output: .normal, epoch: 4),
      .backpressure)
    XCTAssertEqual(output.audioEpoch, 0)
    XCTAssertEqual(output.videoEpoch, 0)
  }

}
