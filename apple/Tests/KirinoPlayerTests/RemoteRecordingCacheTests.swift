import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RemoteRecordingCacheTests: XCTestCase, @unchecked Sendable {
  func testCacheReplayJoinsReceiverExactlyOnceWithoutOpeningAgain() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let headers = RemoteHeaderCounter()
    let identity = try SourceIdentity()
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(
        url: server.url, kind: .recording,
        headers: { await headers.next() }), identity: identity,
      configuration: .init(
        buffers: .init(pastBufferBytes: data.count * 2, futureBufferBytes: 188 * 32)),
      capacity: 4096, serviceID: nil)
    let opened = try await owner.openFresh()
    let first = try readExactly(opened.driver, count: data.count / 2 / 188 * 188)
    opened.driver.cancel()
    await opened.driver.join()
    let before = server.requests.count
    let count = await headers.count
    let admission = try await owner.makeReader(at: .init(value: 3 * 90000, timescale: 90000))
    guard case .hit(let replay, let clock) = admission else {
      await owner.close()
      return XCTFail("retained bootstrap missed")
    }
    XCTAssertEqual(clock.native.coordinate_kind, KIRINO_DVR_RAW_HTTP)
    let bytes = try readToEnd(replay.driver)
    XCTAssertEqual(bytes, data.subdata(in: Int(clock.native.bootstrap_begin)..<data.count))
    XCTAssertEqual(first, data.prefix(first.count))
    XCTAssertEqual(server.requests.count, before)
    inputAssertEqual(await headers.count, count)
    await owner.close()
  }
  func testMissingBootstrapMissesAndFreshOpenUsesExistingIdentityValidation() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(buffers: .init(pastBufferBytes: 188 * 4, futureBufferBytes: 188 * 32)),
      capacity: 4096, serviceID: nil)
    let opened = try await owner.openFresh()
    _ = try readToEnd(opened.driver)
    opened.driver.cancel()
    if case .hit = try await owner.makeReader(at: .init(value: 90000, timescale: 90000)) {
      XCTFail("evicted cache hit")
    }
    let next = try await owner.openFresh()
    XCTAssertEqual(next.sourceID, opened.sourceID)
    XCTAssertGreaterThan(server.requests.count, 1)
    await owner.close()
  }
  func testCachedSeekRebuildsPlaybackWithoutReopeningHTTP() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        backend?.displayedSample = sample
        backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    let catalog = try await session.prepare(
      .http(HTTPRequest(url: server.url, kind: .recording)),
      buffering: .init(pastBufferBytes: data.count * 2, futureBufferBytes: data.count))
    XCTAssertTrue(catalog.seekable)
    inputAssertTrue(await session.dvrSession == nil)
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.presentationInformation().identity == nil, ContinuousClock.now < deadline {
      await Task.yield()
    }
    await session.pause()
    let observed = await session.presentationInformation()
    let position = try XCTUnwrap(observed.position)
    let requests = server.requests.count
    let oldEpoch = await session.epoch
    let snapshot = await session.position()
    _ = try await session.seek(toElapsed: try XCTUnwrap(snapshot.elapsed))
    XCTAssertEqual(server.requests.count, requests)
    inputAssertEqual(await session.inputCapabilities?.recordingCache, .hit)
    inputAssertTrue(await session.epoch > oldEpoch)
    inputAssertTrue(await session.state != .failed)
  }
  func testLocalFileAndPastZeroExposeNoDVRSession() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let url = root.appendingPathComponent(".local/fixtures/avc-stereo.ts")
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    for buffers in [
      PlaybackBufferConfiguration(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 32),
      .init(pastBufferBytes: 0, futureBufferBytes: 188 * 32),
    ] {
      _ = try await session.prepare(.file(url), buffering: buffers)
      inputAssertTrue(await session.dvrSession == nil)
      await session.stop()
    }
  }
  func testBufferedLivePrepareOwnsOneReceiverUntilStop() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      .http(HTTPRequest(url: server.url, kind: .live)),
      buffering: .init(pastBufferBytes: data.count * 2, futureBufferBytes: data.count))
    let preparedOwner = await session.dvrSession
    let owner = try XCTUnwrap(preparedOwner)
    XCTAssertEqual(server.requests.count, 1)
    inputAssertTrue(try await !owner.snapshot().ranges.isEmpty)
    await session.stop()
    inputAssertTrue(await session.dvrSession == nil)
    inputAssertEqual(try await owner.snapshot().lifecycle, .cancelled)
  }
  func testCacheMissRejectsChangedRepresentationWithIfRange() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.reopenChanged, body: data)
    defer { server.stop() }
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(buffers: .init(pastBufferBytes: 188 * 4, futureBufferBytes: 0)),
      capacity: 4096, serviceID: nil)
    let initial = try await owner.openFresh()
    _ = try readToEnd(initial.driver)
    initial.driver.cancel()
    if case .hit = try await owner.makeReader(at: .init(value: 90000, timescale: 90000)) {
      XCTFail("evicted history")
    }
    do {
      _ = try await owner.openFresh()
      XCTFail("changed representation")
    } catch { XCTAssertEqual(error as? InputFailure, .sourceChanged) }
    XCTAssertTrue(server.requests.last!.lowercased().contains("if-range: \"fixture-v1\""))
    await owner.close()
  }
  private func readExactly(_ driver: any InputDriver, count: Int) throws -> Data {
    var result = Data()
    while result.count < count {
      switch driver.read(count - result.count) {
      case .bytes(let data, _): result.append(data)
      case .control: continue
      default: throw InputFailure.ioError
      }
    }
    return result
  }
  private func readToEnd(_ driver: any InputDriver) throws -> Data {
    var result = Data()
    while true {
      switch driver.read(4096) {
      case .bytes(let data, _): result.append(data)
      case .end: return result
      case .control: continue
      case .failure(let error): throw error
      }
    }
  }
}
private actor RemoteHeaderCounter {
  private(set) var count = 0
  func next() -> [String: String] {
    count += 1
    return ["X-Open": String(count)]
  }
}
