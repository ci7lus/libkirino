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

  private static func capture(_ bytes: Int, fixture: String = "bs4k-sdr.mmts") throws -> Data {
    let url = root.appendingPathComponent(".local/fixtures/\(fixture)")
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

  func testPreserveDelayKeepsSyntheticMMTWorkerAndReception() async throws {
    let fixture = MMTApplicationLiveFixture(entry: .broadcast)
    let server = try HTTPFixtureServer(.persistent, body: fixture.initial)
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live, headers: { await gate.headers() }),
      configuration: .init(
        maxTotalBytes: 160 << 20, liveReaderBytes: 4 << 20, dvrIngressBytes: 4 << 20))
    let dvr = try DVRSession(
      configuration: .init(buffers: .init(pastBufferBytes: 4 << 20, futureBufferBytes: 4 << 20)))
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        guard let backend else { return }
        backend.displayedSample = sample
        backend.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
    }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      _ = await dvr.cancel()
      server.stop()
    }
    async let capture: Void = dvr.start(input)
    async let preparing = session.prepare(input)
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 8 << 20, ContinuousClock.now < deadline {
      await Task.yield()
    }
    await gate.release()
    _ = try await (capture, preparing)
    try await session.play()
    server.sendLive(fixture.media(groups: 4..<8))
    var resolved: DVRPosition?
    while resolved == nil, ContinuousClock.now < deadline + .seconds(3) {
      if let proof = try? await session.presentedDVRSourcePosition() {
        resolved = try? await dvr.resolvePresentedPosition(proof)
      }
      if resolved == nil { try await Task.sleep(for: .milliseconds(5)) }
    }
    XCTAssertNotNil(resolved)
    let history = try await session.enterDVR(dvr)
    await OutputActor.run {
      backend.onVideoSample = { [weak backend] sample in
        guard let backend, backend.displayedSample == nil else { return }
        backend.displayedSample = sample
        backend.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
    }
    _ = try await session.seekDVR(to: try XCTUnwrap(history.ranges.first?.begin))
    let before = await session.videoDiagnosticScope
    let position = await session.presentationInformation().position
    let connection = await input.statistics().connectionRevision
    let flushes = await backend.physicalFlushCount
    let result = try await session.returnToLive(mode: .preserveDelay)
    XCTAssertEqual(result.reason, .delayPreserved)
    XCTAssertTrue(try XCTUnwrap(result.actual).isTLV)
    inputAssertEqual(await session.videoDiagnosticScope, before)
    inputAssertEqual(await session.presentationInformation().position, position)
    inputAssertEqual(await input.statistics().connectionRevision, connection)
    inputAssertEqual(await backend.physicalFlushCount, flushes)
    inputAssertEqual(await backend.rate, 1)
    inputAssertEqual(try await dvr.snapshot().window, .rolling)
    do {
      _ = try await session.observeMMTApplicationPresentation()
      XCTFail("Delayed DVR must retain its application restriction")
    } catch let error as MMTApplicationDataError { XCTAssertEqual(error, .unsupported) }
    XCTAssertEqual(server.requests.count, 1)
  }

  func testFreshSharedMMTReceptionDoesNotSeedTheEarlierSource() async throws {
    try await freshSharedReception(Self.capture(32 << 20))
  }

  func testFreshSharedTSReceptionDoesNotSeedTheEarlierSource() async throws {
    try await freshSharedReception(
      Data(contentsOf: Self.root.appendingPathComponent(".local/fixtures/avc-stereo.ts")))
  }

  private func freshSharedReception(_ data: Data) async throws {
    let split = min(1 << 20, data.count)
    let server = try HTTPFixtureServer(.persistent, body: Data(data.prefix(split)))
    defer { server.stop() }
    let pacer = Task {
      var request = 0
      var offset = split
      while !Task.isCancelled {
        let current = server.requests.count
        if current != request {
          request = current
          offset = split
        }
        if current > 0, offset < data.count {
          let end = min(data.count, offset + (256 << 10))
          server.sendLive(Data(data[offset..<end]))
          offset = end
        }
        try? await Task.sleep(for: .milliseconds(60))
      }
    }
    defer { pacer.cancel() }
    let httpBytes = 64 << 10
    let readerBytes = 4 << 20
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(
        maxTotalBytes: httpBytes + readerBytes, inputBufferBytes: httpBytes,
        liveReaderBytes: readerBytes))
    let session = await session()
    addTeardownBlock { await session.stop() }
    let failures = DiagnosticMailbox<PlaybackFailureReport?>(nil)
    let openedCatalog = DiagnosticMailbox<PlaybackCatalog?>(nil)
    let observing = Task {
      for await event in await session.events() {
        if case .failure(let value) = event { failures.publish(value) }
        if case .catalog(let value) = event { openedCatalog.publish(value) }
      }
    }
    defer { observing.cancel() }
    let catalog = try await session.prepare(input)
    try await session.play()
    await waitForVideo(session)
    inputAssertTrue(await session.observation().videoFrames > 0)
    _ = await session.inputInformation()
    let original = await session.generation
    await input.stopLivePlaybackForTesting()
    let deadline = ContinuousClock.now + .seconds(15)
    while ContinuousClock.now < deadline, failures.load() == nil {
      if openedCatalog.load().map({ $0.sourceID != catalog.sourceID }) == true { break }
      try await Task.sleep(for: .milliseconds(20))
    }
    XCTAssertNil(failures.load()?.diagnostic)
    XCTAssertNotEqual(try XCTUnwrap(openedCatalog.load()).sourceID, catalog.sourceID)
    inputAssertTrue(await session.generation > original)
    inputAssertTrue(await session.state != .failed)
    inputAssertEqual(await input.statistics().connectionRevision, 2)
    XCTAssertEqual(server.requests.count, 2)
    let refreshed = await session.inputInformation()
    XCTAssertNotEqual(refreshed.format?.sourceID, catalog.capabilities.sourceID)
  }

  func testMMTPlaybackQueueOverflowReopensOnTheSameReception() async throws {
    let data = try Self.capture(128 << 20, fixture: "bs4k-hlg.mmts")
    let split = 1 << 20
    let server = try HTTPFixtureServer(.persistent, body: Data(data.prefix(split)))
    defer { server.stop() }
    let pacer = Task {
      while server.requests.isEmpty, !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(10))
      }
      var offset = split
      while offset < data.count, !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(60))
        let end = min(data.count, offset + (256 << 10))
        server.sendLive(Data(data[offset..<end]))
        offset = end
      }
    }
    defer { pacer.cancel() }
    let dvrConfiguration = try DVRConfiguration(
      buffers: Self.buffers,
      resourceLimits: DVRResourceLimits().recommended(for: Self.buffers))
    let inputConfiguration = try LiveInputConfiguration(
      forDVR: dvrConfiguration,
      liveReaderBytes: 4 << 20, dvrIngressBytes: 4 << 20)
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: inputConfiguration)
    let dvr = try DVRSession(configuration: dvrConfiguration)
    let backend = await OutputActor.run {
      let b = FakeOutput()
      b.autoComplete = true
      return b
    }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      _ = await dvr.cancel()
    }
    let failures = DiagnosticMailbox<PlaybackFailureReport?>(nil)
    let sawRecovery = DiagnosticMailbox(false)
    let observing = Task {
      for await event in await session.events() {
        if case .failure(let value) = event { failures.publish(value) }
        if case .diagnostic(let value) = event,
          value.context?.inputFailure == .readerFellBehind
        {
          sawRecovery.publish(true)
        }
      }
    }
    defer { observing.cancel() }
    async let capture: Void = dvr.start(input)
    _ = try await session.prepare(input)
    try await capture
    try await session.play()
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    await waitForVideo(session)
    inputAssertTrue(await session.observation().videoFrames > 0)
    inputAssertEqual(await input.statistics().reservedBytes, inputConfiguration.maxTotalBytes)
    let original = await session.generation
    let releaseOutput = DispatchSemaphore(value: 0)
    defer { releaseOutput.signal() }
    let blockedOnce = DiagnosticMailbox(false)
    await OutputActor.run {
      backend.onVideoSample = { _ in
        if !blockedOnce.load() {
          blockedOnce.publish(true)
          _ = releaseOutput.wait(timeout: .now() + 8)
        }
      }
    }
    let overflowDeadline = ContinuousClock.now + .seconds(7)
    var overflow: PlaybackInputQueueState?
    while ContinuousClock.now < overflowDeadline, failures.load() == nil {
      let reader = await input.statistics().playbackReader
      if reader?.failure == .readerFellBehind {
        overflow = reader
        break
      }
      try await Task.sleep(for: .milliseconds(20))
    }
    releaseOutput.signal()
    await OutputActor.run { backend.onVideoSample = nil }
    let queue = try XCTUnwrap(overflow, "no real overflow: \(String(reflecting: failures.load()))")
    XCTAssertGreaterThan(try XCTUnwrap(queue.failedWriteBytes), 0)
    XCTAssertLessThanOrEqual(queue.bytes, queue.capacity)
    print("MMT queue overflow \(String(reflecting: queue))")
    let returnDeadline = ContinuousClock.now + .seconds(20)
    while ContinuousClock.now < returnDeadline, failures.load() == nil {
      if sawRecovery.load(), await session.generation > original, await session.state == .playing {
        break
      }
      try await Task.sleep(for: .milliseconds(20))
    }
    if let failure = failures.load() { print("MMT reopen failure \(String(reflecting: failure))") }
    XCTAssertTrue(sawRecovery.load())
    XCTAssertNil(failures.load())
    inputAssertEqual(await session.state, .playing)
    let resumedFrames = await session.observation().videoFrames
    await waitForVideo(session, beyond: resumedFrames, seconds: 5)
    inputAssertTrue(await session.observation().videoFrames > resumedFrames)
    inputAssertEqual(await input.statistics().reservedBytes, inputConfiguration.maxTotalBytes)
    XCTAssertEqual(server.requests.count, 1)
  }

  func testLiveMMTBufferingEntersSeeksAndReturnsToLive() async throws {
    let data = try Self.capture(96 << 20, fixture: "bs4k-hlg.mmts")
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
    while history.ranges.first.map({
      CMTimeSubtract($0.end.time.cmTime, $0.begin.time.cmTime).seconds > 2
    }) != true,
      ContinuousClock.now < deadline
    {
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

    let retained = try await dvr.snapshot()
    let earliest = try XCTUnwrap(retained.ranges.first).begin
    let firstSeek = try await session.seekDVR(to: earliest)
    XCTAssertEqual(firstSeek.requested, earliest)
    XCTAssertGreaterThanOrEqual(
      CMTimeCompare(firstSeek.actual.time.cmTime, earliest.time.cmTime), 0)
    _ = try await session.seekDVR(to: firstSeek.actual)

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
