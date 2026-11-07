// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

/// Live MMT/TLV with buffering keeps a native TLV history: playback enters
/// it at the presented position, seeks inside it and returns to live on the
/// same connection.
final class MMTDVRPlaybackTests: XCTestCase, @unchecked Sendable {
  private static let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()

  private static func capture(_ bytes: Int) throws -> Data {
    let url = root.appendingPathComponent(".local/fixtures/bs4k-sdr.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "MMT fixture missing")
    let handle = try FileHandle(forReadingFrom: url.resolvingSymlinksInPath())
    defer { try? handle.close() }
    return try XCTUnwrap(try handle.read(upToCount: bytes))
  }

  private func session() async -> PlaybackSession {
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        guard let backend else { return }
        backend.displayedSample = sample
        let time = CMSampleBufferGetPresentationTimeStamp(sample)
        if CMTimeCompare(time, backend.currentTime) > 0 { backend.currentTime = time }
      }
      return AppleOutput(backend: backend)
    }
    return await PlaybackSession(output: output, workerFactory: { MediaWorker() })
  }

  private func waitForVideo(_ session: PlaybackSession, beyond frames: Int = 0, seconds: Int = 30)
    async
  {
    let deadline = ContinuousClock.now + .seconds(seconds)
    while ContinuousClock.now < deadline, await session.observation().videoFrames <= frames {
      try? await Task.sleep(for: .milliseconds(20))
    }
  }

  private static let buffers = PlaybackBufferConfiguration(
    pastBufferBytes: 64 << 20, futureBufferBytes: 32 << 20)

  func testLiveMMTBufferingEntersSeeksAndReturnsToLive() async throws {
    let data = try Self.capture(96 << 20)
    let split = 1 << 20
    let server = try HTTPFixtureServer(.persistent, body: Data(data.prefix(split)))
    defer { server.stop() }
    // Live input arrives paced (about three times the broadcast rate)
    // rather than as one burst into the bounded capture queue.
    let pacer = Task {
      while server.requests.isEmpty, !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(10))
      }
      try? await Task.sleep(for: .milliseconds(100))
      var offset = split
      while offset < data.count, !Task.isCancelled {
        let end = min(data.count, offset + (256 << 10))
        server.sendLive(Data(data[offset..<end]))
        offset = end
        try? await Task.sleep(for: .milliseconds(20))
      }
    }
    defer { pacer.cancel() }
    let session = await session()
    addTeardownBlock { await session.stop() }
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .live))), buffering: Self.buffers,
      resourceLimits: DVRResourceLimits(maxTotalBytes: 256 << 20))
    XCTAssertEqual(catalog.capabilities.buffering, .active)
    let current = await session.dvrSession
    let dvr = try XCTUnwrap(current)
    try await session.play()
    await waitForVideo(session)
    inputAssertTrue(await session.observation().videoFrames > 0)

    // The history identifies TLV and indexes playable ranges.
    let deadline = ContinuousClock.now + .seconds(20)
    var history = try await dvr.snapshot()
    while history.ranges.isEmpty, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(50))
      history = try await dvr.snapshot()
    }
    inputAssertEqual(await dvr.status().transport, .tlv)
    let first = try XCTUnwrap(history.ranges.first)
    XCTAssertTrue(first.begin.isTLV)

    // Entry anchors the presented access unit and freezes playback.
    // The first access units can precede any retained restart receipt;
    // the presented position resolves once playback reaches indexed history.
    var anchored: DVRPosition?
    while anchored == nil, ContinuousClock.now < deadline + .seconds(20) {
      let presented = try await session.presentedDVRSourcePosition()
      anchored = try? await dvr.resolvePresentedPosition(presented)
      if anchored == nil { try await Task.sleep(for: .milliseconds(100)) }
    }
    let resolved = try XCTUnwrap(anchored)
    XCTAssertTrue(resolved.isTLV)
    let entered = try await session.enterDVR(dvr)
    inputAssertEqual(await session.state, .paused)
    XCTAssertTrue(entered.window == .active || entered.window == .sealed)
    let range = try XCTUnwrap(entered.ranges.first)

    // Seek inside the history to one second after its first access point.
    let begin = range.begin.time.cmTime
    let end = range.end.time.cmTime
    let target = CMTimeAdd(begin, CMTime(value: 1, timescale: 1))
    XCTAssertLessThan(CMTimeCompare(target, end), 0)
    let position = try entered.position(in: 0, at: PlaybackTime(target, epoch: 0))
    let seek = try await session.seekDVR(to: position)
    XCTAssertTrue(seek.actual.isTLV)
    let landing = CMTimeSubtract(seek.actual.time.cmTime, target).seconds
    XCTAssertLessThan(abs(landing), 0.1, "landed \(landing) s from the target")
    let frames = await session.observation().videoFrames
    // A history seek resumes playback.
    await waitForVideo(session, beyond: frames)
    inputAssertTrue(await session.observation().videoFrames > frames)

    // Return to live on the same connection while input continues.
    let returned = try await session.returnToLive()
    XCTAssertEqual(returned.reason, .jumped)
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(try await dvr.snapshot().window, .rolling)
    XCTAssertEqual(server.requests.count, 1, "the live input is not reopened")
  }

  func testCatchUpFromMMTHistoryCompletesAtTheLiveEdge() async throws {
    let data = try Self.capture(32 << 20)
    let server = try HTTPFixtureServer(.persistent, body: Data(data.prefix(1 << 20)))
    defer { server.stop() }
    let pacer = Task {
      while server.requests.isEmpty, !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(10))
      }
      try? await Task.sleep(for: .milliseconds(100))
      var offset = 1 << 20
      while offset < data.count, !Task.isCancelled {
        let end = min(data.count, offset + (256 << 10))
        server.sendLive(Data(data[offset..<end]))
        offset = end
        try? await Task.sleep(for: .milliseconds(20))
      }
    }
    defer { pacer.cancel() }
    let session = await session()
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .live))), buffering: Self.buffers,
      resourceLimits: DVRResourceLimits(maxTotalBytes: 256 << 20))
    let current = await session.dvrSession
    let dvr = try XCTUnwrap(current)
    try await session.play()
    await pacer.value
    // All input has arrived; the live edge stays where it is.
    try await Task.sleep(for: .milliseconds(500))
    let history = try await dvr.snapshot()
    let range = try XCTUnwrap(history.ranges.first)
    let back = CMTimeSubtract(range.end.time.cmTime, CMTime(value: 2, timescale: 1))
    XCTAssertGreaterThan(CMTimeCompare(back, range.begin.time.cmTime), 0)
    _ = try await session.playDVR(
      dvr, at: try history.position(in: 0, at: PlaybackTime(back, epoch: 0)))
    let returned = try await session.returnToLive(mode: .catchUp(rate: 2))
    XCTAssertEqual(returned.reason, .caughtUp)
    XCTAssertTrue(try XCTUnwrap(returned.actual).isTLV)
    inputAssertEqual(try await dvr.snapshot().window, .rolling)
    XCTAssertEqual(server.requests.count, 1)
  }

  func testRecordingCacheStillPlaysMMTUnbuffered() async throws {
    let server = try HTTPFixtureServer(.range, body: try Self.capture(16 << 20))
    defer { server.stop() }
    let session = await session()
    addTeardownBlock { await session.stop() }
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))),
      buffering: Self.buffers)
    XCTAssertEqual(catalog.capabilities.buffering, .unsupported(.mmtTransport))
  }
}
