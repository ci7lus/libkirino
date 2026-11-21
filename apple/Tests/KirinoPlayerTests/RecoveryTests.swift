// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecoveryTests: XCTestCase, @unchecked Sendable {
  func testCapabilityUpdatesRejectOlderGeneration() async throws {
    let first = FakeMediaWorker()
    let second = FakeMediaWorker()
    let factory = RecoveryWorkers([first, second])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    let source = PlaybackSource.file(URL(fileURLWithPath: "/fixture"))
    let original = try await session.prepare(PlaybackSourceContext(source))
    let oldGeneration = await session.generation
    let update = InputCapabilitySnapshot(
      sourceID: original.sourceID, revision: 2, finite: true,
      reopenable: true, byteLength: 200000, byteSeek: .unavailable, timeSeek: .unavailable,
      knownTimeRange: nil, identityEvidence: original.capabilities.identityEvidence,
      evidence: .unobserved)
    _ = await session.receive(.capabilities(update, generation: oldGeneration))
    inputAssertEqual(await session.inputCapabilities, update)
    let current = try await session.prepare(PlaybackSourceContext(source))
    inputAssertTrue(original.sourceID != current.sourceID)
    _ = await session.receive(.capabilities(update, generation: oldGeneration))
    _ = await session.receive(.capabilities(update, generation: await session.generation))
    inputAssertEqual(await session.inputCapabilities, current.capabilities)
    XCTAssertNil(current.capabilities.knownTimeRange)
    await session.stop()
  }
  @OutputActor private func output() -> (AppleOutput, FakeOutput) {
    let backend = FakeOutput()
    backend.autoComplete = true
    return (AppleOutput(backend: backend), backend)
  }
  private func media(_ seconds: Int64) throws -> OwnedMedia {
    OwnedMedia(
      sample: try SyntheticSamples.video(at: CMTime(value: seconds, timescale: 1)),
      kind: .video,
      trackID: .fixture(100), nativeEpoch: 1, formatID: 1, bytes: 12288)
  }

  func testTimeSeekWaitsForNativeReadinessAfterAudioArrives() async throws {
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 4, timescale: 1)),
      kind: .audio, trackID: .fixture(101), nativeEpoch: 1, formatID: 1, bytes: 4096)
    let replacement = FakeMediaWorker(firstMedia: audio)
    let accepted = expectation(description: "audio accepted before readiness")
    replacement.onMediaAccepted = { accepted.fulfill() }
    let factory = RecoveryWorkers([FakeMediaWorker(), replacement])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let seek = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
    }
    await fulfillment(of: [accepted], timeout: 1)
    inputAssertEqual(await session.state, .preparing)
    var source = KirinoSourcePosition()
    source.observation.source.value = catalog.sourceID.value
    source.observation.acquisition_epoch = 1
    source.physical_offset = 50000
    let stamp = MediaSourceStamp(
      source, workerGeneration: replacement.startedGeneration,
      nativeEpoch: 1, trackRevision: 0, pts: PlaybackTime(value: 5, timescale: 1),
      duration: PlaybackTime(value: 1, timescale: 30))
    _ = await session.receive(
      .seekPrepared(.sample(stamp), generation: replacement.startedGeneration))
    let result = try await seek.value
    XCTAssertEqual(result.actual.mediaTime.cmTime.seconds, 5)
    XCTAssertEqual(result.actual.bytePosition?.offset, 50000)
    await session.stop()
  }

  func testLatestSeekWins() async throws {
    let first = FakeMediaWorker(kinds: [.video])
    let superseded = FakeMediaWorker(kinds: [.video])
    let latest = FakeMediaWorker(kinds: [.video], firstMedia: try media(5))
    let started = expectation(description: "superseded seek started")
    superseded.onStart = { started.fulfill() }
    let factory = RecoveryWorkers([first, superseded, latest])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let epoch = await session.epoch
    let older = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 2, timescale: 1), mode: .exact)
    }
    await fulfillment(of: [started], timeout: 1)
    let result = try await session.seek(
      toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
    do {
      _ = try await older.value
      XCTFail("older seek completed")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(result.actual.mediaTime.value, 5)
    inputAssertEqual(await session.generation, latest.startedGeneration)
    inputAssertEqual(await session.state, .paused)
    _ = await session.receive(.media(try media(2), generation: superseded.startedGeneration))
    inputAssertEqual(await session.acceptedStaleEvents, 0)
    await session.stop()
  }

  func testStopWaitsForSupersededWorkerJoin() async throws {
    let entered = expectation(description: "old worker join entered")
    let barrier = RecoveryJoinBarrier()
    let original = FakeMediaWorker(onJoin: { await barrier.wait(entered: entered) })
    let replacement = FakeMediaWorker()
    let factory = RecoveryWorkers([original, replacement])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    let source = PlaybackSource.file(URL(fileURLWithPath: "/fixture"))
    _ = try await session.prepare(PlaybackSourceContext(source))
    let preparing = Task { try await session.prepare(PlaybackSourceContext(source)) }
    await fulfillment(of: [entered], timeout: 1)
    let stopped = expectation(description: "stop joined the whole retirement chain")
    let stopping = Task {
      await session.stop()
      inputAssertTrue(await barrier.released)
      stopped.fulfill()
    }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.state != .idle && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await session.state, .idle)
    inputAssertEqual(await session.activeWorkers, 1)
    inputAssertEqual(replacement.startedGeneration, 0)
    await barrier.release()
    await fulfillment(of: [stopped], timeout: 1)
    await stopping.value
    do {
      _ = try await preparing.value
      XCTFail("superseded prepare succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testStopDuringReadJoinsWorkerWithinDeadline() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let requested = expectation(description: "server received request")
    server.onRequest = { requested.fulfill() }
    let worker = MediaWorker()
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let preparing = Task {
      try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    }
    await fulfillment(of: [requested], timeout: 2)
    let stopped = expectation(description: "stop cancelled open and joined worker")
    Task {
      await session.stop()
      stopped.fulfill()
    }
    await fulfillment(of: [stopped], timeout: 2)
    do {
      _ = try await preparing.value
      XCTFail("cancelled prepare succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(await session.activeWorkers, 0)
    inputAssertEqual(await session.state, .idle)
  }

  func testRangeIgnoredRejectsSeekBeforeTeardown() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let segment = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let body = (0..<20).reduce(into: Data()) { value, _ in value.append(segment) }
    let server = try HTTPFixtureServer(.ignored, body: body)
    defer { server.stop() }
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    inputAssertFalse(catalog.seekable)
    let generation = await session.generation
    do {
      _ = try await session.seek(
        toElapsed: PlaybackTime(value: 2, timescale: 1), mode: .exact)
      XCTFail("ignored Range became seekable")
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(await session.state, .ready)
    inputAssertEqual(server.requests.count, 1)
    await session.stop()
  }

  @OutputActor func testResumeBufferedLiveKeepsNextPTS() async throws {
    let (output, backend) = output()
    let worker = FakeMediaWorker(kinds: [.video], finite: false, seekable: false)
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    _ = await session.receive(.media(try media(10), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    _ = await session.receive(.media(try media(11), generation: generation))
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(await session.generation, generation)
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 10, timescale: 1), CMTime(value: 11, timescale: 1)])
    inputAssertEqual(await session.automaticReconnectCount, 0)
    await session.stop()
  }

  @OutputActor func testDrainDisconnectedLiveBeforeFailure() async throws {
    let (output, backend) = output()
    let worker = FakeMediaWorker(kinds: [.video], finite: false, seekable: false)
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    _ = await session.receive(.media(try media(10), generation: generation))
    try await session.play()
    backend.videoResult = .backpressure
    _ = await session.receive(.media(try media(11), generation: generation))
    _ = await session.receive(.failed(.failed(code: 6), generation: generation))
    inputAssertEqual(await session.state, .playing)
    backend.videoResult = .accepted
    _ = await session.pump()
    inputAssertEqual(backend.videoPTS.count, 2)
    backend.currentTime = CMTime(value: 12, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .failed)
    inputAssertEqual(await session.automaticReconnectCount, 0)
    await session.stop()
  }

  @OutputActor func testStarvationFreezesCommonClockAndResumesGap() async throws {
    let (output, backend) = output()
    let worker = FakeMediaWorker(kinds: [.video], finite: false, seekable: false)
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    _ = await session.receive(.media(try media(10), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 101, timescale: 10)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    inputAssertEqual(backend.rate, 0)
    _ = await session.receive(.media(try media(11), generation: generation))
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(backend.currentTime, CMTime(value: 101, timescale: 10))
    inputAssertEqual(backend.videoPTS.last, CMTime(value: 11, timescale: 1))
    await session.stop()
  }

  func testPrepareDeadlineIncludesWaitingForHTTPResponse() async throws {
    let server = try HTTPFixtureServer(.headersOnly)
    defer { server.stop() }
    let limits = PlaybackLimits(maxPrepareMilliseconds: 100)
    let (output, _) = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { MediaWorker(limits: limits) })
    let completed = expectation(description: "prepare deadline completes without explicit stop")
    let preparing = Task {
      do {
        _ = try await session.prepare(
          PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
        XCTFail("deadline ignored")
      } catch { inputAssertEqual(error as? PlaybackFailure, .limit) }
      completed.fulfill()
    }
    await fulfillment(of: [completed], timeout: 1)
    await session.stop()
    await preparing.value
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testHTTPRecordingSeeksAllowStartupBeyondRecoveryDeadline() async throws {
    for byteSeek in [false, true] {
      let limits = PlaybackLimits(maxPrepareMilliseconds: 1500, maxRecoveryMilliseconds: 80)
      let factory = RecoveryWorkers([
        FakeMediaWorker(kinds: [.video]),
        FakeMediaWorker(kinds: [.video], firstMedia: try media(5), startDelay: 0.3),
      ])
      let (output, _) = await output()
      let session = PlaybackSession(
        output: output, limits: limits, workerFactory: { factory.next() })
      addTeardownBlock { await session.stop() }
      _ = try await session.prepare(
        PlaybackSourceContext(
          .http(
            HTTPRequest(
              url: URL(string: "https://fixture.invalid/recording")!, kind: .recording))))
      do {
        if byteSeek {
          let result = try await session.seek(toByteFraction: 0.4)
          XCTAssertEqual(result.actual.mediaTime.cmTime.seconds, 5)
        } else {
          let result = try await session.seek(
            toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
          XCTAssertEqual(result.actual.mediaTime.cmTime.seconds, 5)
        }
        inputAssertEqual(await session.state, .paused)
      } catch {
        XCTFail(
          "HTTP recording seek expired before its startup budget, byteSeek=\(byteSeek): \(error)")
      }
      await session.stop()
      inputAssertEqual(await session.activeWorkers, 0)
    }
  }

  func testStalledHTTPRecordingSeekExpiresWithinStartupBudget() async throws {
    let limits = PlaybackLimits(maxPrepareMilliseconds: 600, maxRecoveryMilliseconds: 80)
    let replacement = FakeMediaWorker(kinds: [.video])
    let started = expectation(description: "HTTP recording seek started")
    replacement.onStart = { started.fulfill() }
    let factory = RecoveryWorkers([FakeMediaWorker(kinds: [.video]), replacement])
    let (output, _) = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { factory.next() })
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: URL(string: "https://fixture.invalid/recording")!, kind: .recording))))
    let completed = expectation(description: "stalled HTTP recording seek expires")
    let seeking = Task {
      do {
        _ = try await session.seek(toElapsed: PlaybackTime(value: 5, timescale: 1), mode: .exact)
        XCTFail("stalled seek completed")
      } catch { inputAssertEqual(error as? PlaybackFailure, .limit) }
      completed.fulfill()
    }
    await fulfillment(of: [started], timeout: 1)
    try await Task.sleep(for: .milliseconds(200))
    inputAssertEqual(await session.state, .preparing)
    await fulfillment(of: [completed], timeout: 2)
    inputAssertEqual(await session.state, .failed)
    await session.stop()
    await seeking.value
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testHTTPRecordingSeekCancellationDoesNotWaitForStartupDeadline() async throws {
    let limits = PlaybackLimits(maxPrepareMilliseconds: 1500, maxRecoveryMilliseconds: 80)
    let replacement = FakeMediaWorker(kinds: [.video])
    let started = expectation(description: "HTTP recording seek started")
    replacement.onStart = { started.fulfill() }
    let factory = RecoveryWorkers([FakeMediaWorker(kinds: [.video]), replacement])
    let (output, _) = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { factory.next() })
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: URL(string: "https://fixture.invalid/recording")!, kind: .recording))))
    let completed = expectation(description: "HTTP recording seek cancelled")
    let seeking = Task {
      do {
        _ = try await session.seek(toByteFraction: 0.4)
        XCTFail("cancelled seek completed")
      } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
      completed.fulfill()
    }
    await fulfillment(of: [started], timeout: 1)
    try await Task.sleep(for: .milliseconds(200))
    inputAssertEqual(await session.state, .preparing)
    seeking.cancel()
    await fulfillment(of: [completed], timeout: 1)
    await seeking.value
    await session.stop()
    inputAssertEqual(await session.state, .idle)
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testSeekDeadlineIncludesDecoderReadiness() async throws {
    let limits = PlaybackLimits(maxRecoveryMilliseconds: 100)
    let factory = RecoveryWorkers([
      FakeMediaWorker(kinds: [.video]), FakeMediaWorker(kinds: [.video]),
    ])
    let (output, _) = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { factory.next() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let epoch = await session.epoch
    let completed = expectation(
      description: "seek completes when decoded media never becomes ready")
    let seeking = Task {
      do {
        _ = try await session.seek(toElapsed: PlaybackTime(value: 2, timescale: 1), mode: .exact)
        XCTFail("seek deadline ignored")
      } catch { inputAssertEqual(error as? PlaybackFailure, .limit) }
      completed.fulfill()
    }
    await fulfillment(of: [completed], timeout: 1)
    let failed = await session.state
    await session.stop()
    await seeking.value
    inputAssertEqual(failed, .failed)
  }

  @OutputActor func testFiniteEOFLeavesBufferingNormallyAndResourceLimitFails() async throws {
    let (output, backend) = output()
    let worker = FakeMediaWorker(kinds: [.video])
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let session = PlaybackSession(output: output, limits: limits, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    _ = await session.receive(.media(try media(10), generation: generation))
    try await session.play()
    backend.currentTime = CMTime(value: 11, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .buffering)
    _ = await session.receive(.ended(generation: generation))
    inputAssertEqual(await session.state, .ended)
    await session.stop()
    let limitedWorker = FakeMediaWorker(kinds: [.video])
    let (limitedOutput, _) = self.output()
    let limited = PlaybackSession(
      output: limitedOutput, limits: limits, workerFactory: { limitedWorker })
    _ = try await limited.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let tooLarge = OwnedMedia(
      sample: try SyntheticSamples.video(), kind: .video, trackID: .fixture(100),
      nativeEpoch: 0,
      formatID: 1,
      bytes: 16385)
    _ = await limited.receive(.media(tooLarge, generation: await limited.generation))
    inputAssertEqual(await limited.state, .failed)
    await limited.stop()
  }

  @OutputActor func testRealSeekUsesDecodedTimestampAndPreservesPause() async throws {
    let (output, backend) = output()
    let original = MediaWorker()
    let reopened = MediaWorker()
    let factory = RecoveryWorkers([original, reopened])
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))))
    let oldEpoch = await session.epoch
    let result = try await session.seek(
      toElapsed: PlaybackTime(value: 400, timescale: 1000), mode: .exact)
    inputAssertTrue(result.actual.mediaTime.valid)
    inputAssertEqual(result.actual.epoch, await session.epoch)
    XCTAssertNotEqual(result.actual.epoch, oldEpoch)
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(backend.currentTime, result.actual.mediaTime.cmTime)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(output.audioEpoch, output.videoEpoch)
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while !reopened.hasReachedEnd && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(reopened.hasReachedEnd)
    let video = await session.deliveredVideoFrames
    let audio = await session.deliveredAudioSamples
    XCTAssertGreaterThan(video, 0)
    XCTAssertGreaterThan(audio, 0)
    if let firstVideo = backend.videoPTS.first {
      XCTAssertGreaterThanOrEqual(CMTimeGetSeconds(firstVideo), 1.8 - 0.04)
    }
    inputAssertTrue(
      backend.audioPTS.allSatisfy { CMTimeGetSeconds($0) > 1.8 - 1024.0 / 48000.0 })
    await session.stop()
  }

  func testRepeatedSeekCanUsePositionFromSamePreparedSource() async throws {
    let factory = RecoveryWorkers([
      FakeMediaWorker(kinds: [.video]),
      FakeMediaWorker(kinds: [.video], firstMedia: try media(2)),
      FakeMediaWorker(kinds: [.video], firstMedia: try media(3)),
    ])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let original = await session.epoch
    _ = try await session.seek(toElapsed: PlaybackTime(value: 2, timescale: 1), mode: .exact)
    let result = try await session.seek(
      toElapsed: PlaybackTime(value: 3, timescale: 1), mode: .exact)
    inputAssertEqual(result.actual.mediaTime.value, 3)
    await session.stop()
  }

  @OutputActor func testSelectedServiceContainsOnlyItsPlayableTracks() async throws {
    let (output, _) = output()
    let worker = MediaWorker()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p4-services.ts"))),
      service: .ts(serviceID: 2))
    inputAssertEqual(catalog.tsServiceID, 2)
    inputAssertEqual(catalog.tracks.map(\.kind), [.audio])
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while !worker.hasReachedEnd && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(worker.hasReachedEnd)
    inputAssertEqual(await session.deliveredVideoFrames, 0)
    inputAssertEqual(await session.deliveredAudioSamples, 49152)
    await session.stop()
  }

  func testStopUnblocksDedicatedNativeRead() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.delayed, body: data)
    defer { server.stop() }
    let worker = MediaWorker()
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    let preparing = Task {
      try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    }
    let deadline = ContinuousClock.now + .seconds(2)
    while worker.waitingReaders == 0 && ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertGreaterThan(worker.waitingReaders, 0)
    let stopped = expectation(description: "cancel wakes actual C2 worker read")
    Task {
      await session.stop()
      stopped.fulfill()
    }
    await fulfillment(of: [stopped], timeout: 2)
    do {
      _ = try await preparing.value
      XCTFail("stalled prepare completed")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testSeekCancelsDedicatedReadBeforeOpeningFreshSource() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/duration-vbr.ts"))
    let server = try HTTPFixtureServer(
      .rangeDelayed, body: data, initialBytes: 4096, stallRange: 524288..<1_048_576)
    defer { server.stop() }
    let original = MediaWorker(limits: .init(maxPrepareMilliseconds: 1000))
    let fresh = MediaWorker()
    let factory = RecoveryWorkers([original, fresh])
    let (output, _) = await output()
    let session = PlaybackSession(output: output, workerFactory: { factory.next() })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording))))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while original.waitingReaders == 0 && ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertGreaterThan(original.waitingReaders, 0)
    await session.pause()
    let result = try await session.seek(
      toElapsed: PlaybackTime(value: 400, timescale: 1000), mode: .exact)
    inputAssertTrue(result.actual.mediaTime.valid)
    inputAssertEqual(original.waitingReaders, 0)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testSeekRawByteBudgetFailsWithoutFalseReady() async throws {
    let limits = PlaybackLimits(maxRecoveryBytes: 1024)
    let (output, _) = await output()
    let session = PlaybackSession(
      output: output, limits: limits, workerFactory: { MediaWorker(limits: limits) })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))))
    do {
      _ = try await session.seek(toElapsed: PlaybackTime(value: 400, timescale: 1000), mode: .exact)
      XCTFail("raw seek budget ignored")
    } catch { inputAssertEqual(error as? PlaybackFailure, .limit) }
    inputAssertEqual(await session.state, .failed)
    await session.stop()
  }
}

private actor RecoveryJoinBarrier {
  private(set) var released = false
  private var didEnter = false
  private var waiters: [CheckedContinuation<Void, Never>] = []
  func wait(entered: XCTestExpectation) async {
    if released { return }
    if !didEnter {
      didEnter = true
      entered.fulfill()
    }
    await withCheckedContinuation { waiters.append($0) }
  }
  func release() {
    released = true
    for waiter in waiters { waiter.resume() }
    waiters.removeAll()
  }
}

private final class RecoveryWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [any MediaWorking]
  init(_ workers: [any MediaWorking]) { self.workers = workers }
  func next() -> any MediaWorking { lock.withLock { workers.removeFirst() } }
}
