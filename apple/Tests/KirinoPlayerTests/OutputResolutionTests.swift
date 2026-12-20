// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import ImageIO
import XCTest

@testable import KirinoPlayer

final class OutputResolutionTests: XCTestCase, @unchecked Sendable {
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
  @OutputActor func testOneSegCaptureWithUnspecifiedRange() async throws {
    let fixture = root.appendingPathComponent(".local/fixtures/p5-oneseg.ts")
    for (minimum, width, height): (Int?, Int, Int) in [(nil, 320, 240), (720, 960, 720)] {
      let output = backend()
      let session = PlaybackSession(
        output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
      addTeardownBlock { await session.stop() }
      _ = try await session.prepare(
        PlaybackSourceContext(.file(fixture)), service: .ts(serviceID: 1))
      try await session.play()
      await waitForImage(output)
      let captured = try await session.captureImage(
        .init(includeCaptions: false, minimumOutputHeight: minimum, sdrVideo: .jpeg(quality: 0.95)))
      XCTAssertEqual(
        output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight),
        240)
      let data = try XCTUnwrap(captured.encodedData)
      let encoded = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
      let image = try XCTUnwrap(CGImageSourceCreateImageAtIndex(encoded, 0, nil))
      XCTAssertEqual(image.width, width)
      XCTAssertEqual(image.height, height)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.height, 240)
      XCTAssertNil(captured.metadata.sourceVideoMetadata.colorRange)
      await session.stop()
    }
  }
  @OutputActor func testNativeDimensionsSurviveRecordingSeekAndReprepare() async throws {
    let output = backend()
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
    let file = root.appendingPathComponent(".local/fixtures/avc-stereo.ts")
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    await session.pause()
    _ = try await session.seek(toElapsed: PlaybackTime(value: 400, timescale: 1000), mode: .exact)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    await session.stop()
    _ = try await session.prepare(PlaybackSourceContext(.file(file)))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    await session.stop()
  }
  @OutputActor func testNativeHeightSurvivesLiveReconnect() async throws {
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let output = backend()
    let session = PlaybackSession(
      output: AppleOutput(backend: output), workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    await session.pause()
    try await session.play()
    await waitForImage(output)
    XCTAssertEqual(
      output.displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(CVPixelBufferGetHeight), 240)
    XCTAssertEqual(server.requests.count, 2)
    await session.stop()
  }
  func testNativeHeightSurvivesDVREntryAndSeek() async throws {
    let h = try await DVRPlaybackHarness()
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
    let height = await OutputActor.run {
      (h.output.backend as! FakeOutput).displayedSample.flatMap(CMSampleBufferGetImageBuffer).map(
        CVPixelBufferGetHeight)
    }
    XCTAssertEqual(height, 240)
  }
  @OutputActor func testPiPBurnInDoesNotResizeFrozenSource() async throws {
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
      720)
    await session.pause()
    await session.setPictureInPictureEnabled(false)
    let enlarged = try await session.captureImage(
      .init(includeCaptions: false, minimumOutputHeight: 720))
    XCTAssertEqual(enlarged.image.height, 720)
    let frozen = try await session.captureImage(.init(includeCaptions: false))
    XCTAssertEqual(frozen.metadata.identity, enlarged.metadata.identity)
    XCTAssertEqual(frozen.image.height, 240)
    XCTAssertEqual(frozen.metadata.sourceVideoMetadata.height, 240)
    await session.stop()
  }
  @OutputActor private func waitForImage(_ output: FakeOutput) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while output.displayedSample == nil, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertNotNil(output.displayedSample)
  }
}
