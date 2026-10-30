// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class OutputActivityTests: XCTestCase, @unchecked Sendable {
  private func wait(_ predicate: @Sendable () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while !(await predicate()), ContinuousClock.now < deadline { await Task.yield() }
    inputAssertTrue(await predicate())
  }
  func testSuspensionRejectsLateRasterAndConfigurationDoesNotRestartIt() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(.init(pixelWidth: 960, pixelHeight: 540)),
      raster: { document, request, fonts in
        await gate.enter()
        return try await document.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let position = PlaybackTime(value: 3000, timescale: 1000)
    let scope = CaptionScope(generation: 1, revision: 0)
    await coordinator.request(timeline: timeline, catalog: catalog, at: position, scope: scope)
    try await wait { await gate.count == 2 }
    await coordinator.setNormalActive(false)
    await gate.release()
    try await wait { await coordinator.jobUsage.running == 0 }
    inputAssertEqual(await recorder.results.count, 0)
    for width in 960...970 {
      _ = try await coordinator.setTarget(
        .init(pixelWidth: Int32(width), pixelHeight: 540), output: .normal)
      _ = await coordinator.setSettings(.init(visible: width % 2 == 0), plane: .caption)
      await coordinator.request(
        timeline: timeline, catalog: catalog, at: position,
        scope: .init(generation: 1, revision: UInt64(width)))
    }
    inputAssertEqual(await gate.count, 2)
    inputAssertEqual(await coordinator.jobUsage.pending, 0)
    inputAssertEqual(await recorder.results.count, 0)
    await coordinator.setNormalActive(true)
    _ = await coordinator.setSettings(.init(), plane: .caption)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: position,
      scope: .init(generation: 1, revision: 1000))
    try await wait { await gate.count == 4 }
    await gate.release()
    try await wait { await recorder.results.count == 2 }
  }
  @MainActor func testSuspendedMailboxReleasesImagesAndRejectsLateDelivery() async throws {
    let rendered = try await CaptionInformationTests.result()
    let overlay = CaptionOverlay()
    var deliveries = 0
    let mailbox = CaptionPresentationMailbox { command in
      if case .planes = command { deliveries += 1 }
      command.apply(to: overlay)
    }
    mailbox.update(rendered.key.scope)
    mailbox.presentPlanes(
      [rendered], at: rendered.position, scope: rendered.key.scope, identity: nil)
    try await wait { mailbox.appliedCaption?.caption.state == .available }
    let before = deliveries
    await mailbox.setActivity(.suspended)
    XCTAssertNil(mailbox.appliedCaption?.image)
    XCTAssertNil(mailbox.appliedCaption?.caption.image)
    XCTAssertEqual(mailbox.appliedCaption?.caption.text, rendered.document?.text)
    for _ in 0..<20 {
      mailbox.presentPlanes(
        [rendered], at: rendered.position, scope: rendered.key.scope, identity: nil)
      mailbox.setVisible(true)
    }
    await Task.yield()
    XCTAssertEqual(deliveries, before)
    XCTAssertEqual(mailbox.appliedCaption?.activity, .suspended)
  }
  @OutputActor func testNormalFlushPreservesAudioAndClockAndPiPLane() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 1))
    let sample = try SyntheticSamples.video()
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 1), .accepted)
    output.setRate(1, at: CMTime(value: 2, timescale: 1))
    let audioFlushes = backend.audioFlushCount
    inputAssertTrue(await output.setNormalActivity(.init(activity: .suspended, routeRevision: 1)))
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, CMTime(value: 2, timescale: 1))
    XCTAssertEqual(backend.rate, 1)
    XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: 1), .backpressure)
    XCTAssertEqual(output.enqueueVideo(sample, output: .pictureInPicture, epoch: 1), .accepted)
    let pcm = try SyntheticSamples.audio(at: backend.currentTime)
    XCTAssertEqual(output.enqueueAudio(pcm, epoch: 1), .accepted)
  }
  @OutputActor func testNormalActivityTransitionRetainsCurrentVideoUntilOutputResumes() async throws
  {
    for activity in [PlaybackOutputActivity.suspended, .inactive] {
      let backend = FakeOutput()
      backend.autoComplete = true
      let output = AppleOutput(backend: backend)
      let session = PlaybackSession(
        output: output,
        workerFactory: { FakeMediaWorker(sourceScopedIdentities: true) })
      let catalog = try await session.prepare(
        PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
      let generation = await session.generation
      let videoTrack = try XCTUnwrap(catalog.tracks.first { $0.kind == .video }?.id)
      let audioTrack = try XCTUnwrap(catalog.tracks.first { $0.kind == .audio }?.id)
      let first = CMTime(value: 1, timescale: 1)
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.video(at: first),
            kind: .video, trackID: videoTrack, nativeEpoch: 0, formatID: 1, bytes: 12288,
            workerGeneration: generation), generation: generation))
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.audio(at: first),
            kind: .audio, trackID: audioTrack, nativeEpoch: 0, formatID: 1, bytes: 19200,
            workerGeneration: generation), generation: generation))
      try await session.play()
      try await wait { @OutputActor in
        backend.videoPTS.count == 1 && backend.audioPTS.count == 1 && backend.rate == 1
      }
      let epoch = await session.epoch
      let route = await session.outputActivity()
      XCTAssertEqual(route.activity, .active)
      let audioFlushes = backend.audioFlushCount
      // Model the actor transition after the session publishes active and before the output receives it.
      inputAssertTrue(
        await output.setNormalActivity(
          .init(activity: activity, routeRevision: route.routeRevision)))
      let next = CMTime(value: 31, timescale: 30)
      let sample = try SyntheticSamples.video(at: next)
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: sample,
            kind: .video, trackID: videoTrack, nativeEpoch: 0, formatID: 1, bytes: 12288,
            workerGeneration: generation), generation: generation))
      _ = await session.pump()
      inputAssertEqual(await session.state, .playing)
      inputAssertEqual(await session.observation().pendingMediaBytes, 12288)
      inputAssertEqual(await session.generation, generation)
      XCTAssertEqual(backend.videoPTS, [first])
      XCTAssertEqual(backend.currentTime, first)
      XCTAssertEqual(backend.rate, 1)
      _ = await session.receive(
        .media(
          OwnedMedia(
            sample: try SyntheticSamples.audio(at: next),
            kind: .audio, trackID: audioTrack, nativeEpoch: 0, formatID: 1, bytes: 19200,
            workerGeneration: generation), generation: generation))
      inputAssertTrue(await output.setNormalActivity(route))
      try await wait { @OutputActor in
        _ = await session.pump()
        return backend.videoPTS.count == 2 && backend.audioPTS.count == 2
      }
      inputAssertEqual(await session.state, .playing)
      inputAssertEqual(await session.observation().pendingMediaBytes, 0)
      XCTAssertEqual(backend.videoPTS, [first, next])
      XCTAssertEqual(backend.audioPTS, [first, next])
      XCTAssertEqual(backend.audioFlushCount, audioFlushes)
      XCTAssertEqual(backend.currentTime, first)
      XCTAssertEqual(backend.rate, 1)
      XCTAssertEqual(output.enqueueVideo(sample, output: .normal, epoch: epoch &+ 1), .stale)
      XCTAssertEqual(
        output.enqueueVideo(sample, output: .normal, epoch: epoch, revision: 1), .stale)
      await session.stop()
    }
  }
  func testBothInactiveAdmissionRemainsBoundedAndClockPaced() throws {
    let ledger = MediaAdmission(limits: .init(maxMediaBytes: 16, maxPendingBytes: 32))
    ledger.accept(generation: 1, epoch: 1, audio: 0, video: 0)
    ledger.setNormalActive(false)
    ledger.updatePosition(.init(value: 1000, timescale: 1000))
    func reserve(_ sequence: UInt64, _ pts: Int64) -> MediaReservation? {
      ledger.reserve(
        .init(generation: 1, epoch: 1, revision: 0, sequence: sequence, kind: .video),
        bytes: 16, presentationTime: .init(value: pts, timescale: 1000),
        duration: .init(value: 16, timescale: 1000))
    }
    XCTAssertNil(reserve(1, 2000))
    let due = try XCTUnwrap(reserve(1, 1016))
    XCTAssertTrue(due.staged)
    XCTAssertNil(reserve(2, 1032))
    XCTAssertEqual(ledger.bytes, 16)
    due.release()
    let next = try XCTUnwrap(reserve(2, 1032))
    next.release()
    XCTAssertEqual(ledger.bytes, 0)
  }
  func testSharedEvidenceKeepsGeometryAndPositionWithoutRetainingPixels() throws {
    var evidence = MediaEvidenceHistory(maxRecordsPerKind: 4)
    weak var owner: OwnedMedia?
    let source = PlaybackSourceID(value: 42)
    let track = PlaybackTrackID(sourceID: source, value: 1)
    for serial in 1...20 {
      var native = KirinoSourcePosition()
      native.observation.source.value = source.value
      native.physical_offset = Int64(serial * 188)
      let pts = PlaybackTime(value: Int64(serial), timescale: 1)
      let stamp = MediaSourceStamp(
        native, workerGeneration: 3, nativeEpoch: 4,
        trackRevision: 2, pts: pts, duration: .init(value: 1, timescale: 30))
      let media = OwnedMedia(
        sample: try SyntheticSamples.video(at: pts.cmTime), kind: .video,
        trackID: track, nativeEpoch: 4, formatID: 1, bytes: 12288, videoRevision: 2,
        workerGeneration: 3, sourceStamp: stamp)
      owner = media
      evidence.append(media, epoch: 5)
    }
    XCTAssertNil(owner)
    XCTAssertEqual(evidence.records.count, 4)
    let clock = CMTime(value: 19, timescale: 1)
    XCTAssertEqual(evidence.sourceStamp(at: clock, kind: .video)?.offset, 19 * 188)
    XCTAssertNotNil(
      evidence.captionVideo(
        at: clock, source: source, generation: 3,
        nativeEpoch: 4, videoRevision: 2))
    XCTAssertNil(
      evidence.captionVideo(
        at: clock, source: source, generation: 2,
        nativeEpoch: 4, videoRevision: 2))
    evidence.trim(at: clock)
    XCTAssertEqual(evidence.records.count, 2)
  }
  @OutputActor func testInactiveNormalStillUpdatesContentAndBytePositionWithoutRaster() async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setInlinePresentationVisible(false)
    try await session.setCaptionResolution(.fixed(.init(pixelWidth: 960, pixelHeight: 540)))
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-clearing.ts"))))
    try await session.play()
    try await wait { await session.observation().rendererRate == 1 }
    backend.currentTime = CMTime(value: 1500, timescale: 1000)
    try await wait { await session.captionContent().caption.state == .available }
    let first = await session.captionContent()
    XCTAssertNotNil(first.caption.text)
    try await wait { await session.position().bytePosition != nil }
    let position = await session.position()
    XCTAssertNotNil(position.bytePosition)
    let before = backend.videoPTS.count
    try await session.setCaptionSettings(
      .init(fonts: .init(families: ["Unavailable"])), for: .caption)
    await session.setCaptionsVisible(false)
    await session.setCaptionsVisible(true)
    backend.currentTime = CMTime(value: 2600, timescale: 1000)
    try await wait { await session.captionContent().caption.state == .absent }
    try await wait {
      let next = await session.position()
      return (next.bytePosition?.offset ?? 0) > (position.bytePosition?.offset ?? 0)
    }
    let nextPosition = await session.position()
    XCTAssertGreaterThan(nextPosition.bytePosition?.offset ?? 0, position.bytePosition?.offset ?? 0)
    XCTAssertEqual(backend.videoPTS.count, before)
    inputAssertEqual(await session.captionRenderCount, 0)
    inputAssertEqual(await session.captionResourceUsage().images, 0)
    await session.stop()
  }
}
