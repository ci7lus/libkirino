// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

/// Live DVR retains TS and native TLV. The remote recording cache supports TS
/// only; an MMT recording requested with buffering plays unbuffered on the
/// same input and reports why, instead of failing the request.
final class BufferingFallbackTests: XCTestCase, @unchecked Sendable {
  private static let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
  private static let buffers = PlaybackBufferConfiguration(
    pastBufferBytes: 8 << 20, futureBufferBytes: 1 << 20)

  private static func mmt() throws -> Data {
    let url = root.appendingPathComponent(".local/fixtures/bs4k-hlg.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "MMT fixture missing")
    let handle = try FileHandle(forReadingFrom: url.resolvingSymlinksInPath())
    defer { try? handle.close() }
    return try XCTUnwrap(try handle.read(upToCount: 32 << 20))
  }

  private func session() async -> PlaybackSession {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    return await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
  }

  private func playsAudioAndVideo(_ session: PlaybackSession) async throws {
    try await session.play()
    let deadline = Date().addingTimeInterval(60)
    var observation = await session.observation()
    while Date() < deadline, observation.videoFrames == 0 || observation.audioSamples == 0 {
      try await Task.sleep(for: .milliseconds(50))
      observation = await session.observation()
    }
    XCTAssertGreaterThan(observation.videoFrames, 0)
    XCTAssertGreaterThan(observation.audioSamples, 0)
    XCTAssertNotEqual(observation.state, .failed)
  }

  func testLiveDVRBufferingRetainsMMTOnTheSameConnection() async throws {
    let server = try HTTPFixtureServer(.live, body: try Self.mmt())
    defer { server.stop() }
    let session = await session()
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .live))), buffering: Self.buffers,
      resourceLimits: DVRResourceLimits(maxTotalBytes: 128 << 20))
    XCTAssertEqual(catalog.capabilities.buffering, .active)
    let current = await session.dvrSession
    let dvr = try XCTUnwrap(current)
    inputAssertEqual(await dvr.status().transport, .tlv)
    try await playsAudioAndVideo(session)
    XCTAssertEqual(server.requests.count, 1, "the live input is not reopened")
    await session.stop()
  }

  func testRecordingCachePlaysMMTUnbuffered() async throws {
    let server = try HTTPFixtureServer(.range, body: try Self.mmt())
    defer { server.stop() }
    let session = await session()
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))),
      buffering: Self.buffers)
    XCTAssertEqual(catalog.capabilities.buffering, .unsupported(.mmtTransport))
    try await playsAudioAndVideo(session)
    inputAssertEqual(await session.position().recordingCacheByteRange, nil)
    await session.stop()
  }

  func testTSBufferingStaysActive() async throws {
    let url = Self.root.appendingPathComponent(".local/fixtures/avc-stereo.ts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "TS fixture missing")
    let server = try HTTPFixtureServer(.range, body: try Data(contentsOf: url))
    defer { server.stop() }
    let session = await session()
    let request = HTTPRequest(url: server.url, kind: .recording)
    let buffered = try await session.prepare(
      PlaybackSourceContext(.http(request)), buffering: Self.buffers)
    XCTAssertEqual(buffered.capabilities.buffering, .active)
    inputAssertTrue(await session.position().recordingCacheByteRange != nil)
    let plain = try await session.prepare(PlaybackSourceContext(.http(request)))
    XCTAssertEqual(plain.capabilities.buffering, .inactive)
    inputAssertEqual(await session.position().recordingCacheByteRange, nil)
    await session.stop()
  }
}
