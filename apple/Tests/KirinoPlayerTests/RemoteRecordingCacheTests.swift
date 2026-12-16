import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RemoteRecordingCacheTests: XCTestCase, @unchecked Sendable {
  func testCacheUsesPastOnlyPolicyWithoutLiveRecordingReservations() throws {
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.writerQueueBytes = 64 << 20
    let configuration = DVRConfiguration(
      buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 8 << 20), resourceLimits: limits)
    XCTAssertThrowsError(try configuration.native)
    var liveLimits = try DVRConfiguration(
      buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0), resourceLimits: limits
    ).native
    var live: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    XCTAssertEqual(kirino_dvr_create(nil, &liveLimits, &live, &detail), KIRINO_LIMIT)
    defer { if let live { kirino_dvr_release(live) } }
    XCTAssertNil(live)
    XCTAssertEqual(detail.resource.kind, KIRINO_DVR_RESOURCE_TOTAL)
    let cache = try RemoteRecordingCache(identity: SourceIdentity(), configuration: configuration)
    let data = dvrTransport().prefix(188 * 4)
    cache.feed(Data(data), at: 0)
    XCTAssertEqual(cache.copy(at: 0, maximum: 188), .bytes(Data(data.prefix(188)), offset: 0))
  }

  func testRecordingPrepareUsesCachePolicyWithoutLiveRecordingReservations() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.writerQueueBytes = 64 << 20
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
      buffering: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 8 << 20),
      resourceLimits: limits)
    XCTAssertTrue(catalog.seekable)
    XCTAssertEqual(catalog.capabilities.buffering, .active)
    XCTAssertGreaterThan(server.requests.count, 0)
    inputAssertTrue(await session.dvrSession == nil)

    let requests = server.requests.count
    do {
      _ = try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
        buffering: .init(pastBufferBytes: 0, futureBufferBytes: 0),
        resourceLimits: .init(maxTotalBytes: 0))
      XCTFail("Invalid configuration was accepted with the recording cache disabled")
    } catch let failure as DVRFailure {
      XCTAssertEqual(failure.context.cause, .precondition(.invalidConfiguration))
    }
    XCTAssertEqual(server.requests.count, requests)
  }

  func testRecordingProgressReportsOnlyRetainedFileBytes() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.range, body: data)
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    let capacity = 188 * 64
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
      buffering: .init(pastBufferBytes: capacity, futureBufferBytes: 0))
    let observation = try await session.observeInformation([.progress])
    var iterator = observation.makeAsyncIterator()
    let initial = try await iterator.next()
    await observation.cancel()
    guard case .progress(let position) = initial?.values.first else {
      return XCTFail("Expected recording progress")
    }
    let retained = try XCTUnwrap(position.recordingCacheByteRange)
    XCTAssertFalse(retained.isEmpty)
    XCTAssertLessThanOrEqual(retained.upperBound, UInt64(data.count))
    XCTAssertEqual(retained.count, min(capacity, Int(retained.upperBound)))
  }

  private func confirmTS(_ opened: OpenedRawInput, owner: RemoteRecordingInput) throws {
    let native = try NativeInput(opened.driver)
    defer { withExtendedLifetime(native) {} }
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    var prepared: OpaquePointer?
    XCTAssertEqual(
      kirino_apple_open_input(&source, opened.identity.handle, &config, &prepared, nil), KIRINO_OK)
    let acquired = try XCTUnwrap(prepared)
    defer { kirino_apple_open_input_destroy(acquired) }
    var info = KirinoAppleOpenInputInfo()
    kirino_apple_open_input_info(acquired, &info)
    let transport = try MediaTransport(info.input)
    XCTAssertEqual(transport, .ts)
    try owner.confirm(transport)
    XCTAssertEqual(opened.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
  }
  func testForwardByteSeekIntoPreviouslyCachedDataAfterReopen() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.range, body: data)
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count * 2, futureBufferBytes: 0)), capacity: 4096)
    addTeardownBlock {
      await owner.close()
      server.stop()
    }
    let first = try await owner.openFresh()
    XCTAssertNil(owner.recordingCacheByteRange)
    try confirmTS(first, owner: owner)
    XCTAssertEqual(try readToEnd(first.driver), data)
    XCTAssertEqual(owner.recordingCacheByteRange, 0..<UInt64(data.count))
    first.driver.cancel()

    let reopened = try await owner.openFresh()
    XCTAssertNil(owner.recordingCacheByteRange)
    let offset = 188 * 3
    let seek = reopened.driver.seek(Int64(offset), whence: KIRINO_SEEK_SET)
    XCTAssertEqual(seek.status, KIRINO_OK)
    XCTAssertEqual(seek.actual_offset, Int64(offset))
    XCTAssertEqual(
      try readExactly(reopened.driver, count: 188), data.subdata(in: offset..<offset + 188))
  }

  func testDeferredReopenValidatesResponseBeforeUsingOldCache() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.reopenChanged, body: data)
    defer { server.stop() }
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count * 2, futureBufferBytes: 188 * 32)),
      capacity: 4096)
    let first = try await owner.openFresh()
    _ = try readToEnd(first.driver)
    first.driver.cancel()
    let next = try await owner.openFresh(deferredUntilSeek: true)
    XCTAssertEqual(next.driver.seek(Int64(data.count), whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(next.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    XCTAssertEqual(next.driver.read(188), .failure(.sourceChanged))
    await owner.close()
  }
  func testCachedWorkerOwnsTimePublicationWhenConnectionIsReused() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let prepared = try PreparedSource(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
      buffering: .init(buffers: .init(pastBufferBytes: data.count * 2, futureBufferBytes: 188 * 32))
    )
    let first = try await prepared.open(purpose: .prepare)
    var config = KirinoAppleWorkerConfig()
    let media = try OpenedMediaInput(raw: first, prepared: prepared, config: &config)
    XCTAssertEqual(media.transport, .ts)
    XCTAssertEqual(first.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    _ = try readToEnd(first.driver)
    first.driver.cancel()
    let replay = try await prepared.open(
      purpose: .recordingSeek,
      seek: .mediaTime(.init(value: 3, timescale: 1)))
    defer { replay.driver.cancel() }
    XCTAssertEqual(replay.connection, first.connection)
    XCTAssertNotEqual(replay.id, first.id)
    var time = KirinoRecordingTimeInfo()
    time.source.value = replay.sourceID.value
    time.revision = 1
    time.media_timeline_discontinuous = true
    let current = prepared.capabilities(for: replay, time: time)
    XCTAssertEqual(current.recordingTime?.mediaTimelineDiscontinuous, true)
    time.revision = 2
    time.media_timeline_discontinuous = false
    _ = prepared.capabilities(for: first, time: time)
    XCTAssertEqual(prepared.capabilities(for: replay), current)
    await prepared.shutdown()
  }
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
      capacity: 4096)
    let opened = try await owner.openFresh()
    try confirmTS(opened, owner: owner)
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
  func testUnvalidatedCacheReplayStaysWithinOneHTTPResponse() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.noValidator, body: data, maximumRangeBytes: data.count / 2)
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count * 2, futureBufferBytes: 0)), capacity: 4096)
    addTeardownBlock {
      await owner.close()
      server.stop()
    }
    let opened = try await owner.openFresh()
    try confirmTS(opened, owner: owner)
    XCTAssertEqual(try readToEnd(opened.driver), data)
    opened.driver.cancel()
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertEqual(opened.driver.identityWitness.evidence.confidence, .uncertain)

    let early = PlaybackTime(value: 3, timescale: 1)
    XCTAssertNotNil(try owner.cache.admit(at: early))
    if case .hit = try await owner.makeReader(at: early) {
      XCTFail("Replay crosses the HTTP response boundary")
    }
    guard
      case .hit(let replay, let clock) = try await owner.makeReader(
        at: .init(value: 12, timescale: 1))
    else {
      return XCTFail("Replay within the latest HTTP response missed")
    }
    XCTAssertGreaterThanOrEqual(clock.native.bootstrap_begin, UInt64(data.count / 2))
    XCTAssertEqual(
      try readToEnd(replay.driver), data.suffix(from: Int(clock.native.bootstrap_begin)))
    replay.driver.cancel()
    XCTAssertEqual(server.requests.count, 2)
  }
  func testMissingBootstrapMissesAndFreshOpenUsesExistingIdentityValidation() async throws {
    let data = dvrTransport()
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let owner = try RemoteRecordingInput(
      request: HTTPRequest(url: server.url, kind: .recording),
      identity: SourceIdentity(),
      configuration: .init(buffers: .init(pastBufferBytes: 188 * 4, futureBufferBytes: 188 * 32)),
      capacity: 4096)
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
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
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
    _ = try XCTUnwrap(observed.position)
    let requests = server.requests.count
    let oldEpoch = await session.epoch
    let snapshot = await session.position()
    let retained = try XCTUnwrap(snapshot.recordingCacheByteRange)
    let seek = try await session.seek(toElapsed: try XCTUnwrap(snapshot.elapsed), mode: .exact)
    let after = try XCTUnwrap(seek.actual.recordingCacheByteRange)
    XCTAssertEqual(after.lowerBound, retained.lowerBound)
    XCTAssertGreaterThanOrEqual(after.upperBound, retained.upperBound)
    XCTAssertEqual(server.requests.count, requests)
    inputAssertEqual(await session.inputCapabilities?.recordingCache, .hit)
    inputAssertTrue(await session.epoch > oldEpoch)
    inputAssertTrue(await session.state != .failed)
    await session.stop()
    inputAssertEqual(await session.position().recordingCacheByteRange, nil)
  }
  func testCachedBackwardSeekRetainsMeasuredRecordingDuration() async throws {
    try await assertCachedBackwardSeek(response: .range, mode: .exact)
  }

  func testApproximateBackwardSeekUsesUnvalidatedCacheWithoutNewRange() async throws {
    try await assertCachedBackwardSeek(response: .noValidator, mode: nil)
  }

  private func assertCachedBackwardSeek(
    response: HTTPFixtureServer.Mode, mode: RecordingSeekMode?
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(response, body: data)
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
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))),
      buffering: .init(pastBufferBytes: data.count * 2, futureBufferBytes: data.count))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(5)
    while ContinuousClock.now < deadline {
      if let elapsed = await session.position().elapsed,
        Double(elapsed.value) / Double(elapsed.timescale) >= 2
      {
        break
      }
      try await Task.sleep(for: .milliseconds(10))
    }
    await session.pause()
    let before = await session.position()
    let measured = try XCTUnwrap(before.recordingTime)
    XCTAssertEqual(measured.confidence, .estimated)
    let duration = try XCTUnwrap(measured.duration)
    let range = try XCTUnwrap(measured.knownSeekRange)
    let elapsed = try XCTUnwrap(before.elapsed)
    XCTAssertGreaterThanOrEqual(Double(elapsed.value) / Double(elapsed.timescale), 2)
    let requests = server.requests.count
    let target = PlaybackTime(
      value: elapsed.value - Int64(elapsed.timescale), timescale: elapsed.timescale)
    let seek =
      if let mode {
        try await session.seek(toElapsed: target, mode: mode)
      } else {
        try await session.seek(toElapsed: target)
      }
    let after = await session.position()
    let current = try XCTUnwrap(after.recordingTime)
    XCTAssertEqual(server.requests.count, requests)
    inputAssertEqual(await session.inputCapabilities?.recordingCache, .hit)
    XCTAssertEqual(after.sourceID, before.sourceID)
    XCTAssertEqual(current.duration, duration)
    XCTAssertEqual(current.knownSeekRange, range)
    XCTAssertEqual(current.confidence, measured.confidence)
    XCTAssertFalse(current.mediaTimelineDiscontinuous)
    let landed = try XCTUnwrap(seek.actual.elapsed)
    XCTAssertEqual(landed.cmTime.seconds, target.cmTime.seconds, accuracy: 0.1)
    let information = await session.inputInformation()
    XCTAssertEqual(information.recordingTime, information.capabilities?.recordingTime)
    XCTAssertEqual(information.recordingTime?.duration, duration)
    _ = try await session.seek(toElapsed: target, mode: mode ?? .approximate)
    let repeated = await session.position()
    XCTAssertEqual(server.requests.count, requests)
    inputAssertEqual(await session.inputCapabilities?.recordingCache, .hit)
    XCTAssertEqual(repeated.recordingTime?.duration, duration)
    XCTAssertEqual(repeated.recordingTime?.knownSeekRange, range)
    XCTAssertFalse(try XCTUnwrap(repeated.recordingTime).mediaTimelineDiscontinuous)
    XCTAssertNotNil(repeated.elapsed)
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
      _ = try await session.prepare(PlaybackSourceContext(.file(url)), buffering: buffers)
      inputAssertTrue(await session.dvrSession == nil)
      inputAssertEqual(await session.position().recordingCacheByteRange, nil)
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
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))),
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
      capacity: 4096)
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
