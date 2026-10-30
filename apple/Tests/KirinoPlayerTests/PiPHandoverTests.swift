// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import XCTest

@testable import KirinoPlayer

final class PiPHandoverTests: XCTestCase, @unchecked Sendable {
  private func video(
    _ frame: Int, catalog: PlaybackCatalog, generation: UInt64,
    base: Int64 = 0, nativeEpoch: UInt64 = 0,
    format: UInt64 = 1
  ) throws -> OwnedMedia {
    let source = try ImageSamples.video(luma: UInt8(80 + frame))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
    CVBufferSetAttachment(
      pixel, kCVImageBufferChromaLocationTopFieldKey,
      kCVImageBufferChromaLocation_Left, .shouldPropagate)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: base * 30 + Int64(frame), timescale: 30),
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: nil, sampleBuffer: source,
        sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleBufferOut: &sample), noErr)
    let serial = UInt64(frame + 1)
    return OwnedMedia(
      sample: try XCTUnwrap(sample), kind: .video,
      trackID: try XCTUnwrap(catalog.tracks.first(where: { $0.kind == .video })?.id),
      nativeEpoch: nativeEpoch, formatID: format, bytes: CVPixelBufferGetDataSize(pixel),
      workerGeneration: generation,
      sampleID: .init(serial: serial, decodedFrameSerial: serial, outputIndex: 0))
  }
  @OutputActor func testPreparedOfferResumingAfterActivationRetainsDeferredPiPIntent() async throws
  {
    let (session, backend, catalog) = try await prepared()
    await session.setPictureInPicturePrepared(true)
    let generation = await session.generation
    let incoming = try video(31, catalog: catalog, generation: generation, format: 2)
    backend.pipAutoComplete = false
    let delivery = Task { await session.receive(.media(incoming, generation: generation)) }
    try await wait { backend.pipIsFlushing }
    await session.setPictureInPictureEnabled(true)
    backend.completePiPFlush()
    backend.pipAutoComplete = true
    inputAssertTrue(await delivery.value)
    backend.currentTime = CMTime(value: 29, timescale: 30)
    let deadline = ContinuousClock.now + .seconds(1)
    while !backend.pipVideoPTS.contains(CMTime(value: 31, timescale: 30)), .now < deadline {
      _ = await session.pump()
      try await Task.sleep(for: .milliseconds(2))
    }
    XCTAssertTrue(
      backend.pipVideoPTS.contains(CMTime(value: 31, timescale: 30)),
      "The prepared-era receive resumed after activation but never reached PiP: \(backend.pipVideoPTS.map(CMTimeGetSeconds))"
    )
    await session.stop()
  }
  @OutputActor private func prepared() async throws -> (
    PlaybackSession, FakeOutput, PlaybackCatalog
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: { FakeMediaWorker(kinds: [.video], sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    for frame in 0...30 {
      inputAssertTrue(
        await session.receive(
          .media(
            try video(
              frame, catalog: catalog,
              generation: generation), generation: generation)))
      if frame == 0 { try await session.play() }
    }
    try await wait {
      _ = await session.pump()
      return backend.videoPTS.count == 31
    }
    XCTAssertEqual(backend.videoPTS.count, 31)
    return (session, backend, catalog)
  }
  @OutputActor private func wait(_ condition: @OutputActor () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(2)
    while !(await condition()), .now < deadline { try await Task.sleep(for: .milliseconds(2)) }
    inputAssertTrue(await condition())
  }
  @OutputActor func testActiveSuspensionPreservesBoundedLeadAndEarlyInlineRemainder() async throws {
    let (session, backend, _) = try await prepared()
    let before = await session.observation()
    let audioFlushCount = backend.audioFlushCount
    await session.setPictureInPictureEnabled(true)
    try await wait { backend.pipVideoPTS.count >= 2 }
    XCTAssertTrue(
      backend.pipVideoPTS.allSatisfy { CMTimeCompare($0, CMTime(value: 2, timescale: 30)) <= 0 })
    await session.setPictureInPictureActive(true)
    inputAssertEqual(await session.outputActivity(output: .normal).activity, .suspended)
    inputAssertTrue(await session.observation().retainedOutputBytes > 0)
    for frame in [3, 6] {
      backend.currentTime = CMTime(value: Int64(frame), timescale: 30)
      try await wait {
        _ = await session.pump()
        return backend.pipVideoPTS.contains { CMTimeCompare($0, backend.currentTime) >= 0 }
      }
      XCTAssertTrue(
        backend.pipVideoPTS.allSatisfy {
          CMTimeCompare($0, CMTime(value: Int64(frame + 2), timescale: 30)) <= 0
        })
    }
    let retained = await session.observation()
    XCTAssertLessThanOrEqual(retained.retainedOutputBytes, before.retainedOutputBytes)
    let normalCount = backend.videoPTS.count
    await session.setPictureInPictureActive(false)
    await session.setPictureInPictureEnabled(false)
    try await wait {
      _ = await session.pump()
      let supplied = backend.videoPTS.dropFirst(normalCount)
      return supplied.contains(CMTime(value: 7, timescale: 30))
        && supplied.contains(CMTime(value: 30, timescale: 30))
    }
    XCTAssertTrue(backend.videoPTS.dropFirst(normalCount).contains(CMTime(value: 7, timescale: 30)))
    XCTAssertTrue(
      backend.videoPTS.dropFirst(normalCount).contains(CMTime(value: 30, timescale: 30)))
    XCTAssertEqual(CMTimeCompare(backend.currentTime, CMTime(value: 6, timescale: 30)), 0)
    XCTAssertEqual(backend.audioFlushCount, audioFlushCount)
    inputAssertEqual(await session.generation, before.generation)
    await session.stop()
    inputAssertEqual(await session.observation().retainedOutputBytes, 0)
    try await wait { await session.pictureInPictureUsage().yuvBytes == 0 }
    inputAssertEqual(await session.pictureInPictureUsage().yuvBytes, 0)
  }
  @OutputActor func testDeferredNormalEraVideoDoesNotBlockFollowingAudio() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: { FakeMediaWorker(kinds: [.video, .audio], sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let audioTrack = try XCTUnwrap(catalog.tracks.first(where: { $0.kind == .audio })?.id)
    func audio(at frame: Int) throws -> OwnedMedia {
      OwnedMedia(
        sample: try SyntheticSamples.audio(at: CMTime(value: Int64(frame), timescale: 30)),
        kind: .audio, trackID: audioTrack, nativeEpoch: 0, formatID: 1, bytes: 19200,
        workerGeneration: generation)
    }
    _ = await session.receive(.media(try audio(at: 0), generation: generation))
    for frame in 0...30 {
      _ = await session.receive(
        .media(
          try video(frame, catalog: catalog, generation: generation),
          generation: generation))
      if frame == 0 { try await session.play() }
    }
    try await wait {
      _ = await session.pump()
      return backend.videoPTS.count == 31
    }
    await session.setPictureInPictureEnabled(true)
    await session.setPictureInPictureActive(true)
    let audioBefore = backend.audioPTS.count
    inputAssertTrue(
      await session.receive(
        .media(
          try video(
            31, catalog: catalog,
            generation: generation), generation: generation)))
    inputAssertTrue(await session.receive(.media(try audio(at: 3), generation: generation)))
    try await wait {
      _ = await session.pump()
      return backend.audioPTS.count > audioBefore
    }
    XCTAssertGreaterThan(backend.audioPTS.count, audioBefore)
    XCTAssertEqual(CMTimeCompare(backend.currentTime, .zero), 0)
    XCTAssertFalse(backend.pipVideoPTS.contains(CMTime(value: 31, timescale: 30)))
    backend.currentTime = CMTime(value: 29, timescale: 30)
    try await wait {
      _ = await session.pump()
      return backend.pipVideoPTS.contains(CMTime(value: 31, timescale: 30))
    }
    await session.stop()
  }
  @OutputActor func testHeldRendererRecoveryPreservesUnconsumedNormalInterval() async throws {
    let (session, backend, _) = try await prepared()
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    let surface = await MainActor.run { VideoSurface() }
    try await session.connectPictureInPicture(
      surface.renderer, binding: UUID(),
      sourceIncarnation: snapshot.sourceIncarnation)
    await session.setPictureInPictureEnabled(true)
    try await wait { !backend.pipVideoPTS.isEmpty }
    await session.setPictureInPictureActive(true)
    backend.pipAutoComplete = false
    backend.pipRequiresFlush = true
    let recovery = Task { await session.setInlinePresentationVisible(true) }
    try await wait { backend.pipIsFlushing }
    backend.currentTime = CMTime(value: 3, timescale: 30)
    _ = await session.pump()
    backend.completePiPFlush()
    backend.pipAutoComplete = true
    await recovery.value
    for frame in [3, 6] {
      let position = CMTime(value: Int64(frame), timescale: 30)
      let leadEnd = CMTime(value: Int64(frame + 2), timescale: 30)
      backend.currentTime = position
      func hasCurrentInterval() -> Bool {
        backend.pipVideoPTS.contains {
          CMTimeCompare($0, position) >= 0 && CMTimeCompare($0, leadEnd) <= 0
        }
      }
      let deadline = ContinuousClock.now + .seconds(1)
      while !hasCurrentInterval(), .now < deadline {
        _ = await session.pump()
        try await Task.sleep(for: .milliseconds(2))
      }
      XCTAssertTrue(
        hasCurrentInterval(),
        "Current-source renderer recovery lost the queued interval at \(CMTimeGetSeconds(position)): \(backend.pipVideoPTS.map(CMTimeGetSeconds))"
      )
      XCTAssertEqual(CMTimeCompare(backend.currentTime, position), 0)
    }
    await session.stop()
  }
  @OutputActor func testOrderedPendingHandoverSurvivesRefusedLiveOffer() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: CMTime(value: 3, timescale: 1), epoch: 8))
    let gate = PiPHandoverCompositionHold()
    let branch = PiPVideoBranch(
      output: output, captions: CaptionCoordinator(apply: { _ in }),
      composer: {
        await gate.hold()
        return try await YUVCaptionCompositor.make(outputBudget: $0)
      })
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    let caption = CaptionScope(generation: 4, revision: 0)
    inputAssertEqual(
      await branch.offer(
        try video(
          0, catalog: catalog, generation: 4,
          base: 3),
        scope: scope, captionScope: caption, timeline: timeline, catalog: catalog, order: .ordered),
      .admitted)
    try await wait { await gate.count == 1 }
    for frame in 1...2 {
      inputAssertEqual(
        await branch.offer(
          try video(
            frame, catalog: catalog, generation: 4,
            base: 3),
          scope: scope, captionScope: caption, timeline: timeline, catalog: catalog, order: .ordered
        ), .admitted)
    }
    inputAssertEqual(
      await branch.offer(
        try video(
          3, catalog: catalog, generation: 4,
          base: 3),
        scope: scope, captionScope: caption, timeline: timeline, catalog: catalog), .backpressure)
    try await wait { await gate.count >= 2 }
    inputAssertEqual(await branch.usage.pending, 1)
    XCTAssertTrue(backend.pipVideoPTS.isEmpty)
    await gate.open()
    try await wait {
      await branch.pump()
      return await branch.usage.running == 0
    }
    XCTAssertTrue(backend.pipVideoPTS.contains(CMTime(value: 92, timescale: 30)))
    XCTAssertFalse(backend.pipVideoPTS.contains(CMTime(value: 93, timescale: 30)))
    XCTAssertTrue(
      zip(backend.pipVideoPTS, backend.pipVideoPTS.dropFirst()).allSatisfy {
        CMTimeCompare($0, $1) < 0
      })
    await branch.setEnabled(false)
    inputAssertEqual(await branch.usage.yuvBytes, 0)
  }
}

private actor PiPHandoverCompositionHold {
  private(set) var count = 0
  private var continuations: [CheckedContinuation<Void, Never>] = []
  private var opened = false
  func hold() async {
    guard !opened else { return }
    count += 1
    await withCheckedContinuation { continuations.append($0) }
  }
  func open() {
    opened = true
    for continuation in continuations { continuation.resume() }
    continuations.removeAll()
  }
}
