// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class ApproximateSeekSessionTests: XCTestCase, @unchecked Sendable {
  private func output() async -> (AppleOutput, FakeOutput) {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    return (await AppleOutput(backend: backend), backend)
  }
  private func duration(_ session: PlaybackSession, catalog: PlaybackCatalog) async {
    var time = KirinoRecordingTimeInfo()
    time.source.value = catalog.sourceID.value
    time.duration = .init(value: 200, timescale: 1, epoch: 0, valid: true)
    time.confidence = KIRINO_DURATION_ESTIMATED
    let c = catalog.capabilities
    let caps = InputCapabilitySnapshot(
      sourceID: c.sourceID, revision: c.revision + 1,
      finite: true, reopenable: true, byteLength: 10000, byteSeek: .available,
      timeSeek: .unavailable, knownTimeRange: nil, identityEvidence: c.identityEvidence,
      evidence: c.evidence, recordingTime: RecordingTimeInformation(time))
    _ = await session.receive(.capabilities(caps, generation: await session.generation))
  }
  func testUnavailableFailsBeforeChangingPlayback() async throws {
    let first = FakeMediaWorker(kinds: [.video])
    let (output, backend) = await output()
    let session = PlaybackSession(output: output, workerFactory: { first })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let flushes = await backend.physicalFlushCount
    let before = await session.position()
    do {
      _ = try await session.seek(toElapsed: .init(value: 10, timescale: 1))
      XCTFail()
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await backend.physicalFlushCount, flushes)
    inputAssertEqual(await session.state, before.state)
    await session.stop()
  }
  func testOrdinaryPrepareDoesNotAdmitSeek() async throws {
    let worker = FakeMediaWorker(kinds: [.video])
    worker.automaticallyAcknowledgeInitialSelection = false
    let (output, backend) = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let prepare = Task {
      try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    }
    await until { worker.latestVideoSelection != nil }
    try await Task.sleep(for: .milliseconds(20))
    inputAssertEqual(await session.state, .preparing)
    inputAssertEqual(await session.videoSelectionSnapshot.availability, .pending)
    let generation = await session.generation
    let flushes = await backend.physicalFlushCount
    do {
      _ = try await session.seek(toElapsed: .init(value: 0, timescale: 1))
      XCTFail()
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await backend.physicalFlushCount, flushes)
    await session.stop()
    do {
      _ = try await prepare.value
      XCTFail()
    } catch {}
  }
  func testTimeSeekUsesOneEstimatedByteOffsetInEachDirection() async throws {
    let next = FakeMediaWorker(
      kinds: [.video], firstMedia: try FrozenPresentationTests.frame(value: 100, pts: 17))
    let previous = FakeMediaWorker(
      kinds: [.video], firstMedia: try FrozenPresentationTests.frame(value: 50, pts: 6))
    let workers = ApproximateWorkers([FakeMediaWorker(kinds: [.video]), next, previous])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    await duration(session, catalog: catalog)
    let capabilities = await session.position().seekCapabilities
    XCTAssertEqual(capabilities.elapsed, .available)
    let result = try await session.seek(toElapsed: .init(value: 15, timescale: 1))
    XCTAssertEqual(next.startedSeek, .byteOffset(750))
    XCTAssertEqual(result.requested.value, 15)
    XCTAssertEqual(result.actual.mediaTime.cmTime.seconds, 17)
    XCTAssertEqual(result.actual.state, .paused)
    await duration(session, catalog: catalog)
    let backward = try await session.seek(toElapsed: .init(value: 5, timescale: 1))
    XCTAssertEqual(previous.startedSeek, .byteOffset(250))
    XCTAssertEqual(backward.requested.value, 5)
    XCTAssertEqual(backward.actual.mediaTime.cmTime.seconds, 6)
    XCTAssertEqual(workers.count, 3)
    await session.stop()
  }
  func testSupersedingApproximationUsesDurationDuringPendingSeek() async throws {
    let workers = ApproximateWorkers((0..<3).map { _ in FakeMediaWorker(kinds: [.video]) })
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    await duration(session, catalog: catalog)
    let a = Task { try await session.seek(toElapsed: .init(value: 10, timescale: 1)) }
    await until { workers.count == 2 }
    let b = Task { try await session.seek(toElapsed: .init(value: 20, timescale: 1)) }
    await until { workers.count == 3 && workers.last.startedSeek == .byteOffset(1000) }
    do {
      _ = try await a.value
      XCTFail()
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    XCTAssertEqual(workers.last.startedSeek, .byteOffset(1000))
    await session.stop()
    do {
      _ = try await b.value
      XCTFail()
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
  }
  func testEndBeforeLandingFailsEvenWithoutMedia() async throws {
    let workers = ApproximateWorkers([
      FakeMediaWorker(kinds: [.video]), FakeMediaWorker(kinds: [.video]),
    ])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    await duration(session, catalog: catalog)
    let seek = Task { try await session.seek(toElapsed: .init(value: 10, timescale: 1)) }
    await until { workers.count == 2 }
    _ = await session.receive(.seekPrepared(.end, generation: await session.generation))
    do {
      _ = try await seek.value
      XCTFail()
    } catch {
      inputAssertEqual(error as? PlaybackFailure, .failed(code: Int32(KIRINO_END.rawValue)))
    }
    await session.stop()
  }
  func testHTTPApproximationUsesOneRangeAndMeasuredLanding() async throws {
    try await assertHTTPApproximationUsesOneRange(mode: .range)
  }

  func testHTTPApproximateCacheMissUsesOneRangeAndMeasuredLanding() async throws {
    try await assertHTTPApproximationUsesOneRange(
      mode: .noValidator,
      buffering: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0))
  }

  private func assertHTTPApproximationUsesOneRange(
    mode: HTTPFixtureServer.Mode, buffering: PlaybackBufferConfiguration? = nil
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(mode, body: data)
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server.stop()
    }
    let source = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
    let catalog =
      if let buffering {
        try await session.prepare(source, buffering: buffering)
      } else {
        try await session.prepare(source)
      }
    let measured = try XCTUnwrap(catalog.capabilities.recordingTime?.duration)
    let before = server.requests.count
    let result = try await session.seek(toElapsed: .init(value: 12, timescale: 1))
    let requests = Array(server.requests.dropFirst(before))
    XCTAssertEqual(requests.count, 1)
    XCTAssertTrue(requests.first?.lowercased().contains("\r\nrange: bytes=") == true)
    if buffering != nil {
      inputAssertEqual(await session.inputCapabilities?.recordingCache, .miss)
    }
    XCTAssertEqual(result.actual.recordingTime?.duration, measured)
    XCTAssertTrue(try XCTUnwrap(result.actual.elapsed).valid)
    XCTAssertNotEqual(result.actual.elapsed?.cmTime.seconds, 12)
    XCTAssertGreaterThan(try XCTUnwrap(result.actual.bytePosition?.offset), 0)
  }
  private func rateWithoutAnchor(
    _ session: PlaybackSession, catalog: PlaybackCatalog,
    kind: PlaybackTrack.Kind
  ) async throws -> RecordingSeekRate {
    var native = KirinoAppleSeekRateInfo()
    native.observation.source.value = catalog.sourceID.value
    native.observation.acquisition_epoch = 1
    native.epoch = 1
    native.service_id = try XCTUnwrap(catalog.tsServiceID)
    native.track = try XCTUnwrap(catalog.tracks.first { $0.kind == kind }).id.native
    native.available = true
    native.byte_delta = 100
    native.interval_us = 1_000_000
    let generation = await session.generation
    let rate = RecordingSeekRate(native, generation: generation)
    _ = await session.receive(
      .progress(
        WorkerProgress(
          seekRate: rate, epoch: 1,
          audioDrained: false, videoDrained: false, inputBytes: 100,
          audioRevision: 0, videoRevision: 0, videoOverflows: 0), generation: generation))
    inputAssertEqual(await session.recordingSeekRate, rate)
    return rate
  }
  func testSeekLandingOverrideDoesNotBecomeApproximateAnchor() async throws {
    let workers = ApproximateWorkers(
      (0..<2).map { _ in
        FakeMediaWorker(kinds: [.video], sourceScopedIdentities: true)
      })
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { workers.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    await duration(session, catalog: catalog)
    let seek = Task { try await session.seek(toElapsed: .init(value: 15, timescale: 1)) }
    await until {
      guard workers.count == 2 else { return false }
      return await session.videoSelectionSnapshot.availability == .available
    }
    let generation = await session.generation
    _ = await session.receive(.capabilities(catalog.capabilities, generation: generation))
    let rate = try await rateWithoutAnchor(session, catalog: catalog, kind: .video)
    let landing = MediaSourceStamp(
      .init(
        observation: .init(source: .init(value: catalog.sourceID.value), acquisition_epoch: 1),
        physical_offset: 2500), workerGeneration: generation, nativeEpoch: 1, trackRevision: 0,
      pts: .init(value: 20, timescale: 1, epoch: 1),
      duration: .init(value: 1, timescale: 1, epoch: 1))
    XCTAssertNil(rate.value?.anchor)
    _ = await session.receive(.seekPrepared(.sample(landing), generation: generation))
    let result = try await seek.value
    XCTAssertEqual(result.actual.bytePosition?.offset, 2500)
    XCTAssertEqual(result.actual.seekCapabilities.elapsed, .unavailable(.approximationUnavailable))
    await session.stop()
  }
  func testAudioApproximationUsesAudioHistoryWhileVideoPermitIsPreserved() async throws {
    let worker = FakeMediaWorker(sourceScopedIdentities: true)
    let (output, backend) = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let audio = try XCTUnwrap(catalog.tracks.first { $0.kind == .audio }).id
    let stamp = MediaSourceStamp(
      .init(
        observation: .init(source: .init(value: catalog.sourceID.value), acquisition_epoch: 1),
        physical_offset: 2000), workerGeneration: generation, nativeEpoch: 1, trackRevision: 0,
      pts: .init(value: 10, timescale: 1, epoch: 1),
      duration: .init(value: 1, timescale: 1, epoch: 1))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: CMTime(value: 10, timescale: 1)),
          kind: .audio, trackID: audio, nativeEpoch: 1, formatID: 1, bytes: 0,
          workerGeneration: generation, sourceStamp: stamp), generation: generation))
    let unavailable = TrackSelectionResult(
      sourceID: catalog.sourceID, requestRevision: 0,
      appliedRevision: 0, outputRevision: 0, appliedTrack: nil, availability: .unavailable,
      reason: .trackMissing)
    _ = await session.receive(.videoSelection(unavailable, generation: generation))
    inputAssertEqual(await session.videoSelectionSnapshot.availability, .unavailable)
    _ = try await rateWithoutAnchor(session, catalog: catalog, kind: .audio)
    await OutputActor.run { backend.currentTime = CMTime(value: 10, timescale: 1) }
    let position = await session.position()
    XCTAssertNil(position.bytePosition)
    XCTAssertEqual(position.seekCapabilities.elapsed, .available)
    await session.stop()
  }
  private func until(_ predicate: @escaping @Sendable () async -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      if await predicate() { return }
      await Task.yield()
    }
    XCTFail("seek did not start")
  }
}
private final class ApproximateWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private let workers: [FakeMediaWorker]
  private var index = 0
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  var count: Int { lock.withLock { index } }
  var last: FakeMediaWorker { lock.withLock { workers[index - 1] } }
  func next() -> FakeMediaWorker {
    lock.withLock {
      defer { index += 1 }
      return workers[index]
    }
  }
}
