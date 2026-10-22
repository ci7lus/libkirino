import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRPlaybackTests: XCTestCase, @unchecked Sendable {
  func testPlayDVRReturnsRequestedAndActuallyPresentedPosition() async throws {
    try await checkFile("avc-stereo")
  }
  func testAudioOnlyAndVideoOnlyDVRReportFirstPresentationTime() async throws {
    try await checkFile("p3-audio-only")
    try await checkFile("p3-video-only")
  }
  func testInterlacedDVRReportsPresentedFieldTime() async throws {
    try await checkFile("p3-interlaced")
  }
  func testCaptionPlanesAndBMLTransportReplayFromDVR() async throws {
    try await checkFile("group2-captions")
  }
  private func checkFile(_ filename: String) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/\(filename).ts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: HTTPRequest(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 128 * 1024 * 1024, dvrIngressBytes: 4 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count + 188,
          futureBufferBytes: 188 * 128), resourceLimits: limits))
    try await dvr.start(input)
    var snapshot = try await dvr.snapshot()
    let deadline = ContinuousClock.now + .seconds(3)
    while snapshot.retainedEnd < UInt64(data.count / 4096 * 4096 - 188),
      ContinuousClock.now < deadline
    {
      await Task.yield()
      snapshot = try await dvr.snapshot()
    }
    snapshot = try await dvr.finish()
    let rangeIndex = filename == "group2-captions" ? snapshot.ranges.count - 1 : 0
    let range = try XCTUnwrap(
      snapshot.ranges.indices.contains(rangeIndex) ? snapshot.ranges[rangeIndex] : nil)
    let offset = min(Int64(36000), max(1, (range.end.time.value - range.begin.time.value) / 2))
    let requested = try snapshot.position(
      in: rangeIndex,
      at: PlaybackTime(
        value: range.begin.time.value + offset,
        timescale: 90000, epoch: range.begin.time.epoch))
    let firstPresentation = DVRFirstPresentation()
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        backend?.displayedSample = sample
        backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
        firstPresentation.observe(sample)
      }
      if filename == "p3-audio-only" {
        backend.onAudioSample = { [weak backend] sample in
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
          firstPresentation.observe(sample)
        }
      }
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let result = try await session.playDVR(dvr, at: requested)
    XCTAssertEqual(result.requested, requested)
    XCTAssertEqual(result.actual.sourceID, requested.sourceID)
    XCTAssertLessThanOrEqual(result.accessPoint.time.value, requested.time.value)
    let expected = try XCTUnwrap(firstPresentation.time)
    let ticks = CMTimeConvertScale(expected, timescale: 90000, method: .roundHalfAwayFromZero)
    XCTAssertEqual(result.actual.time.value, ticks.value, filename)

    inputAssertEqual(await session.epoch, result.presentationEpoch)
    let presented = await session.presentationInformation()
    XCTAssertNotNil(presented.identity)
    await session.stop()
  }
  func testEnterDVRAnchorsPresentedPESAndFreezesPlayback() async throws {
    let h = try await DVRPlaybackHarness()
    defer { h.server.stop() }
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
    }
    try await h.session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.presentationInformation().identity == nil, ContinuousClock.now < deadline
    { await Task.yield() }
    let proof = try await h.session.presentedDVRSourcePosition()
    let before = try await h.dvr.resolvePresentedPosition(proof)
    let snapshot = try await h.session.enterDVR(h.dvr)
    inputAssertEqual(await h.session.state, .paused)
    let frozen = await h.session.presentationInformation()
    XCTAssertTrue(frozen.frozen)
    XCTAssertNotNil(frozen.identity)
    XCTAssertGreaterThan(snapshot.retainedEnd, before.native.pes_offset)
    XCTAssertTrue(snapshot.window == .active || snapshot.window == .sealed)
    let result = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    XCTAssertEqual(result.actual.sourceID, before.sourceID)
    await h.session.stop()
    _ = await h.dvr.cancel()
  }

  func testPauseDVRThenPlayAttachesCurrentLiveEdgeWithoutAnotherHTTP() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    _ = try await h.session.seekDVR(to: try XCTUnwrap(snapshot.ranges.first?.begin))
    await h.session.pause()
    let revision = await h.input.statistics().connectionRevision
    let oldEpoch = await h.session.epoch
    let playing = Task { try await h.session.play() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(h.data)
    try await playing.value
    XCTAssertEqual(h.server.requests.count, 1)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    inputAssertTrue(await h.session.epoch > oldEpoch)
    inputAssertEqual(await h.session.state, .playing)
    inputAssertEqual(try await h.dvr.snapshot().window, .rolling)
  }
  func testSealedExitClearsTokensAndStartsFreshReception() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    XCTAssertEqual(snapshot.window, .sealed)
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
    let old = try XCTUnwrap(snapshot.ranges.first?.begin)
    let revision = await h.input.statistics().connectionRevision
    try await h.session.returnToLive()
    XCTAssertEqual(h.server.requests.count, 2)
    inputAssertEqual(await h.input.statistics().connectionRevision, revision + 1)
    do {
      _ = try await h.session.playDVR(h.dvr, at: old)
      XCTFail("old generation admitted")
    } catch PlaybackFailure.dvr(.rejected(let reason)) {
      XCTAssertEqual(reason.rawValue, KIRINO_DVR_STALE_IDENTITY.rawValue)
    }
  }
  func testSealedExitWithRecordingRejoinsSameReceiver() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    let path = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    defer {
      if FileManager.default.fileExists(atPath: path.path) {
        try? FileManager.default.removeItem(at: path)
      }
    }
    let job = try await h.dvr.record(from: .liveEdge, to: path)
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    XCTAssertEqual(snapshot.window, .sealed)
    let revision = await h.input.statistics().connectionRevision
    let returning = Task { try await h.session.returnToLive() }
    await waitForLiveSubscription(h.input)
    h.server.sendLive(h.data)
    try await returning.value
    inputAssertEqual(await h.input.statistics().connectionRevision, revision)
    XCTAssertEqual(h.server.requests.count, 1)
    try await job.finish()
    let result = await job.result()
    XCTAssertEqual(result.end, .finished)
    let saved = try Data(contentsOf: path)
    let range = try result.savedRange(at: 0)
    let input = h.data + h.data
    XCTAssertEqual(
      saved,
      input.subdata(
        in: Int(range.beginOffset)..<Int(range.beginOffset + result.completePacketBytes)))
    XCTAssertGreaterThan(result.completePacketBytes, 0)
  }

  func testReturnFailurePreservesFrozenFrameWithoutResumingDVR() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    _ = try await h.session.enterDVR(h.dvr)
    let before = await h.session.presentationInformation()
    h.server.stop()
    do {
      try await h.session.returnToLive()
      XCTFail("closed server accepted")
    } catch {}
    let after = await h.session.presentationInformation()
    XCTAssertTrue(after.frozen)
    XCTAssertEqual(after.identity, before.identity)
    inputAssertEqual(await h.session.state, .failed)
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
  }
  func testStopCancelsDelayedLiveReturnWithoutLateSourceCommit() async throws {
    let h = try await DVRPlaybackHarness(futureBytes: 0)
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    _ = try await h.session.enterDVR(h.dvr)
    await h.headerGate.blockNext()
    let returning = Task { try await h.session.returnToLive() }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.headerGate.calls < 2, ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await h.headerGate.calls, 2)
    let stopping = Task { await h.session.stop() }
    while await h.input.statistics().activeHTTPRequests != 0, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await h.input.statistics().activeHTTPRequests, 0)
    await h.headerGate.release()
    await stopping.value
    do {
      try await returning.value
      XCTFail("late live return committed")
    } catch {}
    inputAssertEqual(await h.session.state, .idle)
    XCTAssertEqual(h.server.requests.count, 1)
  }

  func testRapidDVRSeeksCannotCommitAnOlderPresentation() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let begin = try XCTUnwrap(snapshot.ranges.first?.begin)
    let firstPosition = try snapshot.position(
      in: 0, at: .init(value: begin.time.value + 18000, timescale: 90000))
    let secondPosition = try snapshot.position(
      in: 0, at: .init(value: begin.time.value + 54000, timescale: 90000))
    let oldGeneration = await h.session.generation
    let first = Task { try await h.session.seekDVR(to: firstPosition) }
    while await h.session.generation == oldGeneration { await Task.yield() }
    let second = try await h.session.seekDVR(to: secondPosition)
    do { _ = try await first.value } catch PlaybackFailure.cancelled {}
    inputAssertEqual(await h.session.epoch, second.presentationEpoch)
    let receipt = await h.session.presentationInformation()
    XCTAssertEqual(receipt.identity?.scope.epoch, second.presentationEpoch)
  }

  func testOpenTailBuffersAndFinishedTailEndsWithoutAutomaticLiveReturn() async throws {
    let h = try await DVRPlaybackHarness()
    addTeardownBlock {
      await h.session.stop()
      _ = await h.dvr.cancel()
      h.server.stop()
    }
    try await h.session.play()
    await waitForPresentation(h.session)
    let snapshot = try await h.session.enterDVR(h.dvr)
    let range = try XCTUnwrap(snapshot.ranges.first)
    _ = try await h.session.seekDVR(to: range.begin)
    await OutputActor.run {
      (h.output.backend as! FakeOutput).currentTime = CMTime(
        value: range.end.time.value + 90000, timescale: 90000)
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .buffering, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .buffering)
    _ = try await h.dvr.finish()
    let endDeadline = ContinuousClock.now + .seconds(3)
    while await h.session.state != .ended, ContinuousClock.now < endDeadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    inputAssertEqual(await h.session.state, .ended)
    XCTAssertEqual(h.server.requests.count, 1)
  }
  private func waitForPresentation(_ session: PlaybackSession) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.presentationInformation().identity == nil, ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertTrue(await session.presentationInformation().identity != nil)
  }
  private func waitForLiveSubscription(_ input: LiveInputSession) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 72 * 1024 * 1024, ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertTrue(await input.statistics().reservedBytes >= 72 * 1024 * 1024)
  }

}

private final class DVRPlaybackHarness: @unchecked Sendable {
  let server: HTTPFixtureServer
  let input: LiveInputSession
  let dvr: DVRSession
  let session: PlaybackSession
  let output: AppleOutput
  let data: Data
  let headerGate: DVRHeaderGate
  init(futureBytes: Int = 4 * 1024 * 1024) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    server = try HTTPFixtureServer(.persistent, body: data)
    let gate = DVRHeaderGate()
    headerGate = gate
    input = try LiveInputSession(
      request: HTTPRequest(
        url: server.url, kind: .live,
        headers: { await gate.headers() }),
      configuration: .init(
        maxTotalBytes: 128 * 1024 * 1024,
        liveReaderBytes: 4 * 1024 * 1024, dvrIngressBytes: 4 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    dvr = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count + 188,
          futureBufferBytes: futureBytes), resourceLimits: limits))
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] sample in
        backend?.displayedSample = sample
        backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
      }
      return AppleOutput(backend: backend)
    }
    self.output = output
    session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let input = input
    let dvr = dvr
    let session = session
    async let capture: Void = dvr.start(input)
    async let playback = session.prepare(input)
    let deadline = ContinuousClock.now + .seconds(3)
    while await input.statistics().reservedBytes < 72 * 1024 * 1024, ContinuousClock.now < deadline
    { await Task.yield() }
    await gate.release()
    _ = try await (capture, playback)
  }
}

private final class DVRFirstPresentation: @unchecked Sendable {
  private let lock = NSLock()
  private var value: CMTime?
  func observe(_ sample: CMSampleBuffer) {
    lock.withLock { if value == nil { value = CMSampleBufferGetPresentationTimeStamp(sample) } }
  }
  var time: CMTime? { lock.withLock { value } }
}
