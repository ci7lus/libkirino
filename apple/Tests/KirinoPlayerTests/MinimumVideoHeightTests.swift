// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import XCTest

@testable import KirinoPlayer

private actor VideoHeightJoinGate {
  var entered = false
  private var continuation: CheckedContinuation<Void, Never>?
  func wait() async {
    entered = true
    await withCheckedContinuation { continuation = $0 }
  }
  func release() {
    continuation?.resume()
    continuation = nil
  }
}

final class MinimumVideoHeightTests: XCTestCase, @unchecked Sendable {
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  @OutputActor private func backend() -> FakeOutput {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onVideoSample = { [weak backend] sample in
      backend?.displayedSample = sample
      backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
    }
    return backend
  }
  @OutputActor func testHeightValidationAndIdleConfiguration() async throws {
    let worker = FakeMediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend()), workerFactory: { worker })
    inputAssertEqual(await session.minimumVideoHeight, nil)
    for valid: Int? in [nil, 1, 540, 2160, nil, 540] {
      try await session.setMinimumVideoHeight(valid)
      inputAssertEqual(await session.minimumVideoHeight, valid)
    }
    for invalid in [0, -1, 2161, Int.max] {
      do {
        try await session.setMinimumVideoHeight(invalid)
        XCTFail("invalid height accepted")
      } catch { inputAssertEqual(error as? PlaybackFailure, .invalidValue) }
      inputAssertEqual(await session.minimumVideoHeight, 540)
    }
    await session.stop()
  }
  @OutputActor func testRejectsChangesDuringPreparePlaybackPauseAndStopCleanup() async throws {
    let gate = VideoHeightJoinGate()
    let worker = FakeMediaWorker(onJoin: { await gate.wait() }, startDelay: 0.1)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend()), workerFactory: { worker })
    try await session.setMinimumVideoHeight(540)
    let preparing = Task {
      try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    }
    let deadline = ContinuousClock.now + .seconds(2)
    while await session.state != .preparing, ContinuousClock.now < deadline { await Task.yield() }
    for state in [PlaybackState.preparing, .ready, .playing, .paused] {
      if state == .ready { _ = try await preparing.value }
      if state == .playing { try await session.play() }
      if state == .paused { await session.pause() }
      inputAssertEqual(await session.state, state)
      do {
        try await session.setMinimumVideoHeight(720)
        XCTFail("active configuration changed")
      } catch { inputAssertEqual(error as? PlaybackFailure, .invalidState) }
    }
    let stopping = Task { await session.stop() }
    let stopDeadline = ContinuousClock.now + .seconds(2)
    while !(await gate.entered), ContinuousClock.now < stopDeadline { await Task.yield() }
    inputAssertTrue(await gate.entered)
    inputAssertEqual(await session.state, .idle)
    do {
      try await session.setMinimumVideoHeight(720)
      XCTFail("cleanup configuration changed")
    } catch { inputAssertEqual(error as? PlaybackFailure, .invalidState) }
    await gate.release()
    await stopping.value
    try await session.setMinimumVideoHeight(720)
    inputAssertEqual(await session.minimumVideoHeight, 720)
  }
  @OutputActor func testConfigurationSurvivesRecordingSeekAndReprepare() async throws {
    let output = backend()
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
    try await session.setMinimumVideoHeight(540)
    let file = root.appendingPathComponent(".local/fixtures/avc-stereo.ts")
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 540)
    await session.pause()
    _ = try await session.seek(toElapsed: PlaybackTime(value: 400, timescale: 1000))
    inputAssertEqual(await session.minimumVideoHeight, 540)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 540)
    await session.stop()
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 540)
    await session.stop()
    try await session.setMinimumVideoHeight(nil)
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    await session.stop()
  }
  @OutputActor func testMinimumHeightSurvivesLiveReconnect() async throws {
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let output = backend()
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
    try await session.setMinimumVideoHeight(540)
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 540)
    await session.pause()
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 540)
    XCTAssertEqual(server.requests.count, 2)
    await session.stop()
  }
  func testMinimumHeightSurvivesDVREntryAndSeek() async throws {
    let h = try await DVRPlaybackHarness(minimumVideoHeight: 540)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let snapshot = try await h.session.enterDVR(h.dvr)
    _ = try await h.session.seekDVR(to: XCTUnwrap(snapshot.ranges.first?.begin))
    inputAssertEqual(await h.session.minimumVideoHeight, 540)
    let height = await OutputActor.run {
      (h.output.backend as! FakeOutput).displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(
        CVPixelBufferGetHeight)
    }
    XCTAssertEqual(height, 540)
  }
  @OutputActor func testPiPSeedsAndFrozenCoverRetainScaledSamples() async throws {
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let output = backend()
    output.onPiPVideoSample = { [weak output] sample in
      output?.pipDisplayedSample = sample
      output?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
    }
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    try await session.setMinimumVideoHeight(540)
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    await waitForImage(output)
    await session.setPictureInPicturePrepared(true)
    await session.setPictureInPictureEnabled(true)
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.captionInformation(output: .pictureInPicture).identity == nil,
      ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertTrue(await session.captionInformation(output: .pictureInPicture).identity != nil)
    XCTAssertEqual(
      output.pipDisplayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight),
      540)
    await session.pause()
    let captured = try await session.captureImage(
      .init(output: .pictureInPicture, includeCaptions: false))
    XCTAssertEqual(captured.image.height, 540)
    XCTAssertEqual(captured.metadata.sourceVideoMetadata.height, 240)
    await session.setPictureInPictureEnabled(false)
    let frozen = try await session.captureImage(.init(includeCaptions: false))
    XCTAssertEqual(frozen.image.height, 540)
    XCTAssertEqual(frozen.metadata.sourceVideoMetadata.height, 240)
    await session.stop()
  }
  @OutputActor private func waitForImage(_ output: FakeOutput) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while output.displayedSample == nil, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertNotNil(output.displayedSample)
  }
}
