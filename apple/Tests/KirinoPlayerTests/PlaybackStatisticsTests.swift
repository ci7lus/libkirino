// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class PlaybackStatisticsTests: XCTestCase, @unchecked Sendable {
  private func fixture(_ name: String) -> URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/\(name).ts")
  }

  @OutputActor func testNativePlaybackPublishesFormatAndTrackBitrates() async throws {
    let url = fixture("group3-images")
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    let clock = backend.advancingClock()
    let display = backend.displayingAtClock()
    defer {
      display.cancel()
      clock.cancel()
    }

    let idle = await session.playbackStatistics()
    XCTAssertNil(idle.sourceID)
    XCTAssertTrue(idle.trackBitrates.isEmpty)

    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    let tracks = await session.trackInformation().tracks
    let video = try XCTUnwrap(tracks.first { $0.kind == .video })
    let audio = try XCTUnwrap(tracks.first { $0.kind == .audio })
    XCTAssertEqual(video.video?.nominalFrameRate?.numerator, 30)
    XCTAssertEqual(video.video?.nominalFrameRate?.denominator, 1)
    XCTAssertEqual(video.codecMetadata?.profileName, "Constrained Baseline")
    XCTAssertEqual(video.codecMetadata?.levelName, "1.3")

    try await session.play()
    let deadline = ContinuousClock.now + .seconds(6)
    var statistics = await session.playbackStatistics()
    while ContinuousClock.now < deadline,
      statistics.decodedVideo == nil || statistics.decodedAudio == nil
        || statistics.trackBitrates.count < 2
    {
      try await Task.sleep(for: .milliseconds(25))
      statistics = await session.playbackStatistics()
    }
    let decoded = try XCTUnwrap(statistics.decodedVideo)
    XCTAssertEqual(statistics.sourceID, video.id.sourceID)
    XCTAssertEqual(decoded.trackID, video.id)
    XCTAssertEqual(decoded.codec, .h264)
    XCTAssertEqual(decoded.bitDepth, 8)
    XCTAssertEqual(decoded.fieldOrder, .progressive)
    XCTAssertNotEqual(decoded.decodeMode, .unknown)
    let state = await session.state
    let output =
      "state=\(state), rate=\(backend.rate), seconds=\(backend.currentTime.seconds), audio=\(backend.audioPTS.count), video=\(backend.videoPTS.count)"
    XCTAssertEqual(statistics.decodedAudio?.trackID, audio.id, output)
    XCTAssertNotNil(statistics.decodedAudio?.codecMetadata?.profileName, output)
    XCTAssertEqual(Set(statistics.trackBitrates.map(\.trackID)), Set([audio.id, video.id]), output)
    XCTAssertTrue(
      statistics.trackBitrates.allSatisfy { $0.bitsPerSecond > 0 && $0.payloadBytes > 0 })

    await session.stop()
    let stopped = await session.playbackStatistics()
    XCTAssertNil(stopped.decodedVideo)
    XCTAssertTrue(stopped.trackBitrates.isEmpty)
    XCTAssertNotEqual(stopped.generation, statistics.generation)
    XCTAssertEqual(statistics.decodedVideo?.trackID, video.id)
  }

  @OutputActor func testVideoProcessingReportsWhatAppliesToTheVideo() async throws {
    let film = DeinterlaceMode(.bwdif, output: .perFrame, inverseTelecine: true)
    let cases: [(String, DeinterlaceMode, VideoProcessing)] = [
      ("group3-images", film, .progressive),
      ("audio-delivery-interlaced", film, .deinterlaced(.bwdif, output: .perFrame)),
      ("audio-delivery-interlaced", DeinterlaceMode(), .deinterlaced(.yadif, output: .perField)),
      ("telecine", film, .inverseTelecine),
    ]
    for (name, mode, expected) in cases {
      let backend = FakeOutput()
      backend.autoComplete = true
      let session = PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker(deinterlace: mode) })
      addTeardownBlock { await session.stop() }
      // Accept one picture, so that reading ahead stops inside the film cycles.
      backend.onVideoSample = { [weak backend] _ in backend?.videoResult = .backpressure }
      let idle = await session.playbackStatistics()
      XCTAssertNil(idle.videoProcessing)

      _ = try await session.prepare(PlaybackSourceContext(.file(fixture(name))))
      try await session.play()
      let deadline = ContinuousClock.now + .seconds(6)
      var processing = await session.playbackStatistics().videoProcessing
      while ContinuousClock.now < deadline, processing != expected {
        try await Task.sleep(for: .milliseconds(25))
        processing = await session.playbackStatistics().videoProcessing
      }
      XCTAssertEqual(processing, expected, "\(name) \(mode)")

      await session.stop()
      let stopped = await session.playbackStatistics()
      XCTAssertNil(stopped.videoProcessing)
    }
  }
}
