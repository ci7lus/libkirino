// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import XCTest

@testable import KirinoPlayer

final class LivePauseTests: XCTestCase, @unchecked Sendable {
  func testReconnectWaitsForFrozenCoverBeforeStartingAudioClock() async throws {
    try await checkReconnectCover(hidingBeforeReady: false)
  }

  func testHidingUnreadyFrozenCoverResumesAudioClock() async throws {
    try await checkReconnectCover(hidingBeforeReady: true)
  }

  func testReconnectWaitsForFirstVideoAfterFrozenCoverIsReady() async throws {
    try await checkReconnectCover(hidingBeforeReady: false, refusingVideo: true)
  }

  func testHidingUnacceptedFrozenVideoResumesAudioClock() async throws {
    try await checkReconnectCover(hidingBeforeReady: true, refusingVideo: true)
  }

  private func checkReconnectCover(hidingBeforeReady: Bool, refusingVideo: Bool = false)
    async throws
  {
    let workers = LiveWorkers([
      FakeMediaWorker(finite: false, seekable: false),
      FakeMediaWorker(finite: false, seekable: false),
    ])
    let output = await Self.output()
    let backend = await OutputActor.run { output.backend as! FakeOutput }
    let cover = await MainActor.run { LateCoverReadiness() }
    let session = PlaybackSession(
      output: output, coverIsReady: { cover.ready }, workerFactory: { workers.next() })
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    let first = try Self.frame(generation: generation, value: 40)
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 1, timescale: 1), frames: 96000),
      kind: .audio, trackID: .fixture(101), nativeEpoch: first.nativeEpoch,
      formatID: 1, bytes: 384000)
    _ = await session.receive(.media(audio, generation: generation))
    _ = await session.receive(.media(first, generation: generation))
    try await session.play()
    await OutputActor.run { backend.displayedSample = first.sample }
    await session.pause()
    inputAssertTrue(await session.observation().presentationFrozen)
    if refusingVideo {
      await MainActor.run { cover.ready = true }
      await OutputActor.run { backend.videoResult = .backpressure }
    }
    try await session.play()
    let next = await session.generation
    let video = try Self.frame(generation: next, value: 180)
    let before = await backend.videoPTS.count
    let audioBefore = await session.observation().audioSamples
    _ = await session.receive(.media(audio, generation: next))
    _ = await session.receive(.media(video, generation: next))
    await waitUntil { await session.observation().audioSamples > audioBefore }
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    try await Task.sleep(for: .milliseconds(300))
    inputAssertEqual(await backend.rate, 0)
    inputAssertEqual(await backend.videoPTS.count, before)
    inputAssertEqual(await session.observation().droppedVideoFrames, 0)
    if hidingBeforeReady {
      await session.setInlinePresentationVisible(false)
      await waitUntil { await backend.rate == 1 }
      await waitUntil { await backend.currentTime.seconds > 1.1 }
    } else {
      await MainActor.run { cover.ready = true }
      await OutputActor.run { backend.videoResult = .accepted }
      await waitUntil { await backend.videoPTS.count > before }
      await waitUntil { await backend.rate == 1 }
      inputAssertEqual(
        await backend.videoPTS.last, CMSampleBufferGetPresentationTimeStamp(video.sample))
    }
  }

  @OutputActor func testSupersededVideoSelectionCannotReleaseLaterPauseFreeze() async throws {
    let worker = FakeMediaWorker(kinds: [.video], finite: false, seekable: false)
    let output = Self.output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    let media = try Self.frame(generation: generation, value: 40)
    _ = await session.receive(.media(media, generation: generation))
    try await session.play()
    await OutputActor.run { (output.backend as! FakeOutput).displayedSample = media.sample }
    await MainActor.run {}
    await session.pause()
    let frozen = await session.presentationInformation()
    XCTAssertTrue(frozen.frozen)
    await OutputActor.run { (output.backend as! FakeOutput).autoComplete = false }
    let selection = Task { try await session.selectVideo(.disabled) }
    inputAssertTrue(await (output.backend as! FakeOutput).waitForFlush())
    let reconnect = Task { try? await session.play() }
    await waitUntil { await session.state == .preparing }
    let pause = Task { await session.pause() }
    await waitUntil { await session.state == .paused }
    await OutputActor.run {
      let backend = output.backend as! FakeOutput
      backend.autoComplete = true
      backend.completeFlush()
    }
    try await selection.value
    await reconnect.value
    await pause.value
    let current = await session.presentationInformation()
    XCTAssertTrue(current.frozen)
    XCTAssertEqual(current.identity, frozen.identity)
    await session.stop()
  }
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }

  func testLivePauseClosesPeerAndJoinsActualWorker() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let worker = MediaWorker()
    let output = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    await waitUntil { worker.waitingReaders > 0 }
    XCTAssertEqual(server.activeConnections, 1)
    await session.pause()
    await waitUntil { server.peerCloseCount == 1 }
    XCTAssertEqual(server.activeConnections, 0)
    inputAssertEqual(await session.activeWorkers, 0)
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.pendingMediaBytes, 0)
    inputAssertEqual(await session.retainedAudioBytes, 0)
    await session.stop()
  }

  @OutputActor func testLiveSelectionWaitsForSourceClockAndRetainsEstablishedClock() async throws {
    let worker = FakeMediaWorker(kinds: [.audio], finite: false)
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    XCTAssertEqual(worker.latestAudioSelection?.position.valid, false)
    XCTAssertEqual(worker.latestVideoSelection?.position.valid, false)
    try await session.selectAudio(.automatic, dualMono: .main)
    XCTAssertEqual(worker.latestAudioSelection?.position.valid, false)
    await waitForAudioSelection(session, revision: 1)
    let generation = await session.generation
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: CMTime(value: 5, timescale: 1)),
          kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 19200,
          audioRevision: 1), generation: generation))
    try await session.play()
    await waitUntil { await session.observation().audioSamples > 0 }
    try await session.selectAudio(.disabled)
    await waitForAudioSelection(session, revision: 2)
    try await session.selectAudio(.automatic, dualMono: .sub)
    XCTAssertEqual(worker.latestAudioSelection?.position.valid, true)
    XCTAssertEqual(worker.latestAudioSelection?.position.cmTime.seconds, 5)
    await session.stop()
  }

  func testMainAudioSurvivesPauseWithResetPTS() async throws {
    try await checkPauseAudio(.main)
  }
  func testSubAudioSurvivesPauseWithResetPTS() async throws {
    try await checkPauseAudio(.sub)
  }
  private func checkPauseAudio(_ selection: DualMonoSelection) async throws {
    let body = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let output = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.selectAudio(.automatic, dualMono: selection)
    try await session.play()
    let ready = ContinuousClock.now + .seconds(3)
    while await session.observation().audioSamples == 0, ContinuousClock.now < ready {
      await Task.yield()
    }
    let before = await session.observation().audioSamples
    await session.pause()
    await OutputActor.run {
      (output.backend as! FakeOutput).currentTime = CMTime(value: 20, timescale: 1)
    }
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.observation().audioSamples <= before, ContinuousClock.now < deadline {
      await Task.yield()
    }
    let observation = await session.observation()
    XCTAssertGreaterThan(observation.audioSamples, before)
    XCTAssertGreaterThan(observation.nativeProducedAudioBuffers, 0)
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .available)
    inputAssertEqual(await session.audioSelectionSnapshot.dualMono, selection)
    XCTAssertEqual(server.requests.count, 2)
  }

  func testPlayUsesFreshHeadersAndSourceAfterPause() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = HeaderCounter()
    let output = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let original = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: server.url, kind: .live,
            headers: { ["X-Attempt": String(await headers.next())] }))))
    try await session.play()
    await session.pause()
    let oldEpoch = await session.epoch
    try await session.play()
    let current = await session.inputCapabilities
    XCTAssertNotEqual(current?.sourceID, original.sourceID)
    inputAssertTrue(await session.epoch > oldEpoch)
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(server.requests.count, 2)
    XCTAssertTrue(server.requests[0].contains("X-Attempt: 1"))
    if server.requests.count > 1 { XCTAssertTrue(server.requests[1].contains("X-Attempt: 2")) }
    await session.stop()
  }

  func testReconnectResolvesBothOriginalSelectionsWithChangedPIDs() async throws {
    for selection in [DualMonoSelection.main, .sub] {
      try await checkReconnectSelectionsChangedPIDs(selection)
    }
  }
  private func checkReconnectSelectionsChangedPIDs(_ selection: DualMonoSelection) async throws {
    let first = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/live-tagged-a.ts"))
    let second = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/live-tagged-b.ts"))
    let server = try HTTPFixtureServer(.persistent, body: first, reconnectBody: second)
    defer { server.stop() }
    let output = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    let original = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    let audio = try XCTUnwrap(original.tracks.first { $0.kind == .audio })
    let video = try XCTUnwrap(original.tracks.first { $0.kind == .video })
    try await session.selectAudio(.specified(audio.id), dualMono: selection)
    try await session.selectVideo(.specified(video.id))
    await waitUntil { await session.videoSelectionSnapshot.appliedRevision == 1 }
    await waitForAudioSelection(session, revision: 1)
    try await session.play()
    await session.pause()
    let before = await session.observation().audioSamples
    await OutputActor.run {
      (output.backend as! FakeOutput).currentTime = CMTime(value: 20, timescale: 1)
    }
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.observation().audioSamples <= before, ContinuousClock.now < deadline {
      await Task.yield()
    }
    let metrics = await session.observation()
    XCTAssertGreaterThan(metrics.audioSamples, before)
    XCTAssertGreaterThan(metrics.nativeProducedAudioBuffers, 0)
    let appliedAudio = await session.audioSelectionSnapshot
    let appliedVideo = await session.videoSelectionSnapshot
    let source = await session.inputCapabilities?.sourceID
    inputAssertEqual(appliedAudio.requested, .specified(audio.id))
    inputAssertEqual(appliedVideo.requested, .specified(video.id))
    inputAssertEqual(appliedAudio.availability, .available)
    inputAssertEqual(appliedAudio.dualMono, selection)
    inputAssertEqual(appliedVideo.availability, .available)
    inputAssertEqual(appliedAudio.appliedTrack?.sourceID, source)
    inputAssertEqual(appliedVideo.appliedTrack?.sourceID, source)
    XCTAssertNotEqual(source, original.sourceID)
    XCTAssertNotEqual(appliedAudio.appliedTrack, audio.id)
    XCTAssertNotEqual(appliedVideo.appliedTrack, video.id)
    inputAssertEqual(server.requests.count, 2)
    await session.stop()
  }

  func testPauseDuringReconnectRejectsLateOpenSuccessAndPlayCanRetry() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = HeaderGate()
    let session = PlaybackSession(output: await Self.output(), workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(
            url: server.url, kind: .live,
            headers: { try await headers.headers() }))))
    try await session.play()
    await session.pause()
    let reconnect = Task { try await session.play() }
    await waitUntil { await headers.isBlocked }
    let pause = Task { await session.pause() }
    await Task.yield()
    await headers.release()
    await pause.value
    do {
      try await reconnect.value
      XCTFail("a cancelled reconnect succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(await session.state, .paused)
    inputAssertEqual(await session.activeWorkers, 0)
    try await session.play()
    inputAssertEqual(await session.state, .playing)
    XCTAssertEqual(
      server.requests.count, 2, "the cancelled headers callback opened a connection")
    await session.stop()
  }

  func testAudioOnlyPauseDiscardsAudioWithoutInventingVideo() async throws {
    let sample = OwnedMedia(
      sample: try SyntheticSamples.audio(), kind: .audio, trackID: .fixture(100),
      nativeEpoch: 1, formatID: 1, bytes: 19200)
    let worker = FakeMediaWorker(
      kinds: [.audio], finite: false, seekable: false, firstMedia: sample)
    let output = await Self.output()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    try await session.play()
    await session.pause()
    inputAssertEqual(await session.activeWorkers, 0)
    inputAssertEqual(await session.pendingMediaBytes, 0)
    inputAssertEqual(await session.retainedAudioBytes, 0)
    guard case .unavailable(.noDisplayedVideo) = await output.frozenPresentation() else {
      return XCTFail("audio-only pause manufactured a video frame")
    }
    await session.stop()
  }

  func testReconnectFailureKeepsFrozenIdentityUntilActualNewDisplay() async throws {
    let workers = LiveWorkers([
      FakeMediaWorker(kinds: [.video], finite: false, seekable: false),
      FakeMediaWorker(finite: false, seekable: false, startFailure: .unsupported),
      FakeMediaWorker(kinds: [.video], finite: false, seekable: false),
    ])
    let output = await Self.output()
    let cover = await MainActor.run { LateCoverReadiness() }
    let session = PlaybackSession(
      output: output, coverIsReady: { cover.ready }, workerFactory: { workers.next() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let originalGeneration = await session.generation
    let a = try Self.frame(generation: originalGeneration, value: 40)
    _ = await session.receive(.media(a, generation: originalGeneration))
    try await session.play()
    await OutputActor.run { (output.backend as! FakeOutput).displayedSample = a.sample }
    await MainActor.run {}
    await session.pause()
    let paused = await session.observation()
    let frozenProgram = await session.presentedProgramInformation()
    let frozenPresentation = await session.presentationInformation()
    inputAssertEqual(frozenProgram.identity, frozenPresentation.identity)
    XCTAssertNotNil(frozenProgram.identity)
    XCTAssertTrue(paused.presentationFrozen)
    XCTAssertEqual(paused.displayedWorkerGeneration, originalGeneration)
    do {
      try await session.play()
      XCTFail("failed reconnect succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .unsupported) }
    let failed = await session.observation()
    XCTAssertEqual(failed.state, .failed)
    XCTAssertTrue(failed.presentationFrozen)
    XCTAssertEqual(failed.displayedVideoPTS, paused.displayedVideoPTS)
    inputAssertEqual(
      await session.presentedProgramInformation().identity, frozenProgram.identity)
    try await session.play()
    let nextGeneration = await session.generation
    let b = try Self.frame(generation: nextGeneration, value: 180)
    let supplied = await OutputActor.run { output.backend as! FakeOutput }
    let beforeSupply = await supplied.videoPTS.count
    let beforeDrops = await session.observation().droppedVideoFrames
    _ = await session.receive(.media(b, generation: nextGeneration))
    inputAssertEqual(await session.observation().droppedVideoFrames, beforeDrops)
    inputAssertEqual(await supplied.videoPTS.count, beforeSupply)
    await MainActor.run { cover.ready = true }
    await waitUntil {
      return await supplied.videoPTS.count > beforeSupply
    }
    let queued = await session.observation()
    XCTAssertTrue(queued.presentationFrozen, "enqueue was mistaken for real presentation")
    let beforeRecovery = await session.epoch
    await OutputActor.run { output.backend.onEvent?(.routeChanged) }
    await waitUntil { await session.outputEventCount == 1 }
    await waitUntil {
      let current = await session.epoch
      let outputEpoch = await output.videoEpoch
      return current > beforeRecovery && outputEpoch == current
    }
    let afterRecovery = await output.frozenVideo
    XCTAssertNotNil(afterRecovery, "output recovery discarded the frozen presentation")
    let changedEpoch = OwnedMedia(
      sample: b.sample, kind: b.kind, trackID: b.trackID,
      nativeEpoch: b.nativeEpoch + 1, formatID: b.formatID, bytes: b.bytes)
    _ = await session.receive(.media(changedEpoch, generation: nextGeneration))
    let afterNativeEpoch = await output.frozenVideo
    XCTAssertNotNil(afterNativeEpoch, "native epoch recovery discarded the frozen presentation")
    await OutputActor.run { (output.backend as! FakeOutput).displayedSample = b.sample }
    await waitUntil { !(await session.observation()).presentationFrozen }
    let displayed = await session.observation()
    XCTAssertEqual(displayed.displayedWorkerGeneration, nextGeneration)
    inputAssertEqual(
      await session.presentationInformation().identity?.scope.generation, nextGeneration)
    inputAssertEqual(frozenProgram.identity?.scope.generation, originalGeneration)
    XCTAssertEqual(workers.count, 3)
    await session.stop()
    guard case .unavailable(.noDisplayedVideo) = await output.frozenPresentation() else {
      return XCTFail("stop retained frozen output")
    }
  }

  func testConcurrentPlayCoalescesReconnect() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = HeaderGate()
    let session = PlaybackSession(output: await Self.output(), workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(url: server.url, kind: .live, headers: { try await headers.headers() })))
    )
    try await session.play()
    await session.pause()
    let first = Task { try await session.play() }
    await waitUntil { await headers.isBlocked }
    let second = Task { try await session.play() }
    await Task.yield()
    await headers.release()
    try await first.value
    try await second.value
    XCTAssertEqual(server.requests.count, 2)
    await session.stop()
  }

  func testStopDuringReconnectRejectsLateSuccessAndReleasesConfiguration() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let headers = HeaderGate()
    let session = PlaybackSession(output: await Self.output(), workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(url: server.url, kind: .live, headers: { try await headers.headers() })))
    )
    try await session.play()
    await session.pause()
    let reconnect = Task { try await session.play() }
    await waitUntil { await headers.isBlocked }
    let stop = Task { await session.stop() }
    await Task.yield()
    await headers.release()
    await stop.value
    do {
      try await reconnect.value
      XCTFail("stopped reconnect succeeded")
    } catch { inputAssertEqual(error as? PlaybackFailure, .cancelled) }
    inputAssertEqual(await session.state, .idle)
    inputAssertEqual(await session.activeWorkers, 0)
    do {
      try await session.play()
      XCTFail("stop retained its source configuration")
    } catch { inputAssertEqual(error as? PlaybackFailure, .invalidState) }
  }

  private static func frame(generation: UInt64, value: UInt8) throws -> OwnedMedia {
    let frame = try FrozenPresentationTests.frame(value: value, pts: 1)
    CVBufferSetAttachment(
      CMSampleBufferGetImageBuffer(frame.sample)!, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: generation)] as CFDictionary, .shouldPropagate)
    return OwnedMedia(
      sample: frame.sample, kind: .video, trackID: .fixture(100),
      nativeEpoch: frame.nativeEpoch, formatID: frame.formatID, bytes: frame.bytes)
  }

  private func waitUntil(_ condition: @escaping @Sendable () async -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < deadline {
      if await condition() { return }
      try? await Task.sleep(for: .milliseconds(2))
    }
    XCTFail("live operation did not reach its expected state")
  }
  @OutputActor private static func output() -> AppleOutput {
    let backend = FakeOutput()
    backend.autoComplete = true
    return AppleOutput(backend: backend)
  }
}

private final class LiveWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private let workers: [FakeMediaWorker]
  private var index = 0
  var count: Int { lock.withLock { index } }
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  func next() -> FakeMediaWorker {
    lock.withLock {
      precondition(index < workers.count, "unexpected extra connection")
      defer { index += 1 }
      return workers[index]
    }
  }
}

private actor HeaderCounter {
  private var value = 0
  func next() -> Int {
    value += 1
    return value
  }
}
private actor HeaderGate {
  private var count = 0
  private var continuation: CheckedContinuation<Void, Never>?
  var isBlocked: Bool { continuation != nil }
  func headers() async throws -> [String: String] {
    count += 1
    if count == 2 { await withCheckedContinuation { continuation = $0 } }
    return ["X-Attempt": String(count)]
  }
  func release() {
    continuation?.resume()
    continuation = nil
  }
}
