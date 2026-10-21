// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import CoreVideo
import Metal
import XCTest

@testable import KirinoPlayer

final class PiPOutputTests: XCTestCase, @unchecked Sendable {
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/audio-delivery.ts")
  }
  @OutputActor private func exercise(blocked: CaptionOutputID) async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    if blocked == .normal {
      backend.videoResult = .backpressure
    } else {
      backend.pipVideoResult = .backpressure
    }
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    await session.setPictureInPictureEnabled(true)
    _ = try await session.prepare(.file(fixture))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(4)
    while (backend.audioPTS.count < 95
      || (blocked == .normal ? backend.pipVideoPTS.count : backend.videoPTS.count) < 10)
      && ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    if blocked == .normal {
      try await wait {
        guard
          case .available(let frame) = await session.observeDisplayedVideo(
            output: .pictureInPicture)
        else { return false }
        return frame.identity.sampleID?.serial == 50
      }
    } else {
      try await wait { backend.videoPTS.count == 50 }
    }
    inputAssertEqual(await session.observation().nativeProducedVideoFrames, 50)
    let failure = await session.pictureInPictureFailure()
    let usage = await session.pictureInPictureUsage()
    XCTAssertNil(failure, "\(usage)")
    XCTAssertEqual(backend.audioPTS.count, 95)
    XCTAssertGreaterThan(
      blocked == .normal ? backend.pipVideoPTS.count : backend.videoPTS.count, 10)
    XCTAssertTrue(blocked == .normal ? backend.videoPTS.isEmpty : backend.pipVideoPTS.isEmpty)
    let before = backend.audioPTS.count
    XCTAssertGreaterThan(before, 0)
    await session.stop()
    XCTAssertNil(backend.pipDisplayedSample)
    inputAssertEqual(await session.activeWorkers, 0)
  }
  @OutputActor func testBlockedPiPDoesNotBlockNormalVideoOrPCM() async throws {
    try await exercise(blocked: .pictureInPicture)
  }
  @OutputActor func testBlockedNormalDoesNotBlockPiPOrPCM() async throws {
    try await exercise(blocked: .normal)
  }
  @OutputActor func testOneDecoderKDAndAudioRenderer() async throws {
    let surface = await MainActor.run { VideoSurface() }
    let second = await MainActor.run { VideoSurface() }
    let backend = AppleRendererBackend(video: surface.renderer)
    inputAssertTrue(await backend.attachPictureInPicture(second.renderer))
    XCTAssertEqual(backend.synchronizer.renderers.count, 3)
    XCTAssertEqual(
      backend.synchronizer.renderers.filter { $0 is AVSampleBufferAudioRenderer }.count, 1)
    inputAssertTrue(await backend.attachPictureInPicture(nil))
    XCTAssertEqual(backend.synchronizer.renderers.count, 2)
  }
  @OutputActor func testNativeKDProductionIsSharedAcrossBothSinks() async throws {
    var production: [(UInt64, UInt64)] = []
    for enabled in [false, true] {
      let worker = MediaWorker()
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
      let session = PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { worker })
      await session.setPictureInPictureEnabled(enabled)
      _ = try await session.prepare(
        .file(
          fixture.deletingLastPathComponent()
            .appendingPathComponent("audio-delivery-interlaced.ts")))
      try await session.play()
      try await wait { worker.hasReachedEnd }
      let observation = await session.observation()
      production.append(
        (observation.nativeProducedVideoFrames, observation.nativeProducedAudioBuffers))
      XCTAssertGreaterThan(observation.nativeProducedVideoFrames, 50)
      inputAssertEqual(await session.activeWorkers, 1)
      if enabled {
        try await wait { !backend.pipVideoPTS.isEmpty }
        let normalTimes = Set(backend.videoPTS.map { CMTimeGetSeconds($0) })
        XCTAssertTrue(
          backend.pipVideoPTS.allSatisfy { normalTimes.contains(CMTimeGetSeconds($0)) })
        let usage = await session.presentationResourceUsage()
        XCTAssertGreaterThan(usage.peakPiPBytes, 0)
        XCTAssertLessThanOrEqual(usage.peakPiPBytes, 64 * 1024 * 1024)
      }
      await session.stop()
    }
    XCTAssertEqual(production[0].0, production[1].0)
    XCTAssertEqual(production[0].1, production[1].1)
  }
  @OutputActor func testNativeBranchesUseOneAdvancingClockWithoutDisplayProof() async throws {
    let surface = await MainActor.run { VideoSurface() }
    let pipSurface = await MainActor.run { VideoSurface() }
    let backend = AppleRendererBackend(video: surface.renderer)
    inputAssertTrue(await backend.attachPictureInPicture(pipSurface.renderer))
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    await session.setMuted(true)
    await session.setPictureInPictureEnabled(true)
    _ = try await session.prepare(.file(fixture))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while backend.synchronizer.rate == 0 && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    XCTAssertEqual(backend.synchronizer.rate, 1)
    let initial = backend.currentTime
    while CMTimeGetSeconds(CMTimeSubtract(backend.currentTime, initial)) < 0.03
      && ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(5))
    }
    let before = backend.currentTime
    try await Task.sleep(for: .milliseconds(150))
    let after = backend.currentTime
    XCTAssertGreaterThan(CMTimeGetSeconds(CMTimeSubtract(after, before)), 0.1)
    for renderer in [surface.renderer.renderer, pipSurface.renderer.renderer] {
      XCTAssertEqual(CMTimebaseGetRate(renderer.timebase), 1)
      XCTAssertLessThan(
        abs(CMTimeGetSeconds(CMTimeSubtract(CMTimebaseGetTime(renderer.timebase), after))),
        0.05)
    }
    let observation = await session.observation()
    XCTAssertGreaterThan(observation.audioSamples, 0)
    XCTAssertGreaterThan(observation.videoFrames, 0)
    XCTAssertTrue(backend.audio.isMuted)
    XCTAssertEqual(backend.synchronizer.renderers.count, 3)
    await session.stop()
    inputAssertTrue(await backend.attachPictureInPicture(nil))
  }
  @OutputActor private func wait(_ predicate: @OutputActor () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(3)
    while !(await predicate()), ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertTrue(await predicate())
  }
  private func media(
    _ serial: UInt64, time: Double, catalog: PlaybackCatalog,
    timeline: CaptionTimeline, generation: UInt64 = 4, selection: UInt64 = 0
  ) throws -> OwnedMedia {
    let sample = try ImageSamples.video(width: 960, height: 540)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, kCVImageBufferChromaLocationTopFieldKey,
      kCVImageBufferChromaLocation_Left, .shouldPropagate)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 2),
      presentationTimeStamp: CMTime(seconds: time, preferredTimescale: 1000),
      decodeTimeStamp: .invalid)
    var retimed: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: nil, sampleBuffer: sample,
        sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleBufferOut: &retimed),
      noErr)
    let component = try XCTUnwrap(catalog.tracks.first { $0.captionPlane == .caption }?.id)
    let doc = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption,
        at: PlaybackTime(value: 3000, timescale: 1000, epoch: 8),
        settings: CaptionSettings(), revision: 0))
    return OwnedMedia(
      sample: try XCTUnwrap(retimed), kind: .video,
      trackID: PlaybackTrackID(sourceID: catalog.sourceID, value: 88),
      nativeEpoch: doc.nativeEpoch,
      formatID: 1, bytes: CVPixelBufferGetDataSize(pixel), videoRevision: selection,
      workerGeneration: generation,
      sampleID: VideoSampleIdentity(
        serial: serial, decodedFrameSerial: serial, outputIndex: 0))
  }
  @OutputActor func testPiPReceiptChangesOnlyAfterObservedMatchingSample() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: captions)
    await branch.setEnabled(true)
    let scope = CaptionScope(generation: 4, revision: 0)
    let presentation = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    var submitted: CMSampleBuffer?
    backend.onPiPVideoSample = { submitted = $0 }
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline), scope: presentation,
      captionScope: scope, timeline: timeline, catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    inputAssertEqual(
      await captions.information(output: .pictureInPicture, scope: scope).sequence, 0)
    backend.pipDisplayedSample = try SyntheticSamples.video()
    await branch.pump()
    inputAssertEqual(
      await captions.information(output: .pictureInPicture, scope: scope).sequence, 0)
    backend.pipDisplayedSample = try XCTUnwrap(submitted)
    await branch.pump()
    let receipt = await captions.information(output: .pictureInPicture, scope: scope)
    XCTAssertEqual(receipt.sequence, 1)
    XCTAssertEqual(receipt.caption.state, .available)
    XCTAssertEqual(receipt.superimpose.state, .available)
    XCTAssertEqual(receipt.identity?.sampleID?.serial, 1)
    let withCaptions = try await branch.capture(
      includeCaptions: true, budget: PresentationBudget())
    let withoutCaptions = try await branch.capture(
      includeCaptions: false, budget: PresentationBudget())
    XCTAssertEqual(withCaptions.captions?.sequence, receipt.sequence)
    XCTAssertTrue(withCaptions.captionsAreBurned)
    XCTAssertNil(withoutCaptions.captions)
    XCTAssertEqual(withCaptions.identity, withoutCaptions.identity)
    XCTAssertNotEqual(
      try YUVReference.codes(withCaptions.sample, plane: 0, depth: 8),
      try YUVReference.codes(withoutCaptions.sample, plane: 0, depth: 8))
    await branch.pump()
    inputAssertEqual(
      await captions.information(output: .pictureInPicture, scope: scope).sequence, 1)
  }
  @OutputActor func testHeldPiPFrameRemainsIdentifiableWhileLaterFramesEnqueue() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let branch = PiPVideoBranch(output: output, captions: CaptionCoordinator(apply: { _ in }))
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    backend.onPiPVideoSample = {
      if backend.pipDisplayedSample == nil { backend.pipDisplayedSample = $0 }
    }
    for serial in 1...12 {
      await branch.offer(
        try media(
          UInt64(serial), time: 3 + Double(serial) / 10,
          catalog: catalog, timeline: timeline), scope: scope,
        captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
        catalog: catalog)
      try await wait {
        await branch.pump()
        return backend.pipVideoPTS.count == serial
      }
    }
    guard case .available(let observed) = await branch.observation() else {
      XCTFail("The held actual PiP surface lost its retained identity")
      return
    }
    XCTAssertEqual(observed.identity.sampleID?.serial, 1)
    let retained = await branch.usage.retained
    XCTAssertLessThanOrEqual(retained, 8)
    await branch.freeze()
    await branch.invalidate(beforeGeneration: 5, preservingDisplayed: true)
    guard case .available(let frozen) = await branch.observation() else {
      XCTFail("Frozen PiP was lost")
      return
    }
    XCTAssertEqual(frozen.identity, observed.identity)
  }
  @OutputActor func testPiPVideoAloneCanStartClockWhileNormalIsBlocked() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.videoResult = .backpressure
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    await session.setPictureInPictureEnabled(true)
    _ = try await session.prepare(.file(fixture))
    try await session.selectAudio(.disabled)
    try await session.play()
    try await wait { backend.rate == 1 }
    XCTAssertFalse(backend.pipVideoPTS.isEmpty)
    XCTAssertTrue(backend.videoPTS.isEmpty)
    await session.stop()
  }
  func testPiPRasterCacheUsesNativeVideoDimensions() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let captions = CaptionCoordinator(apply: { _ in })
    let input = try media(1, time: 3, catalog: catalog, timeline: timeline)
    let identity = PresentationIdentity(
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8),
      nativeEpoch: input.nativeEpoch, sampleID: input.sampleID, trackID: input.trackID,
      pts: PlaybackTime(value: 3000, timescale: 1000, epoch: 8), duration: .invalid)
    for width in [960, 480] {
      let plan = await captions.videoPlan(
        timeline: timeline, catalog: catalog, identity: identity,
        scope: CaptionScope(generation: 4, revision: 0),
        target: CaptionTarget(pixelWidth: Int32(width), pixelHeight: Int32(width * 9 / 16)))
      let results = await captions.renderVideoPlan(plan)
      let image = try XCTUnwrap(results.first { $0.key.plane == .caption }?.image)
      XCTAssertEqual(image.size.width, Double(width))
    }
  }
  @OutputActor func testLateGPUOutputDropsAndNextSampleRecovers() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = PiPGPUHold()
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let branch = PiPVideoBranch(
      output: output, captions: CaptionCoordinator(apply: { _ in }),
      composer: {
        try await YUVCaptionCompositor.make(
          outputBudget: $0, afterGPU: { await gate.hold() })
      })
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait { await gate.entered }
    backend.currentTime = CMTime(seconds: 3.6, preferredTimescale: 1000)
    await gate.open()
    try await wait { await branch.usage.running == 0 }
    XCTAssertTrue(backend.pipVideoPTS.isEmpty)
    await branch.offer(
      try media(2, time: 4, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    XCTAssertEqual(CMTimeGetSeconds(backend.pipVideoPTS[0]), 4)
    let dropped = await branch.usage.dropped
    XCTAssertGreaterThan(dropped, 0)
  }
  @OutputActor func testResizeHideAndSelectionRejectOldBurnIn() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = PiPGPUHold()
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(
      output: output, captions: captions,
      composer: {
        try await YUVCaptionCompositor.make(
          outputBudget: $0, afterGPU: { await gate.hold() })
      })
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait { await gate.entered }
    _ = try await captions.setTarget(
      CaptionTarget(pixelWidth: 480, pixelHeight: 270), output: .pictureInPicture)
    var hidden = CaptionSettings()
    hidden.visible = false
    _ = await captions.setSettings(hidden, plane: .caption)
    _ = await captions.setSettings(hidden, plane: .superimpose)
    await branch.configurationChanged()
    inputAssertTrue(await output.flushVideo(keepingClock: true, revision: 1))
    await branch.offer(
      try media(2, time: 3.5, catalog: catalog, timeline: timeline, selection: 1),
      scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 1), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    await gate.open()
    try await wait { await branch.usage.running == 0 }
    XCTAssertEqual(backend.pipVideoPTS.count, 1)
    await branch.pump()
    let receipt = await captions.information(
      output: .pictureInPicture, scope: CaptionScope(generation: 4, revision: 1))
    XCTAssertEqual(receipt.identity?.sampleID?.serial, 2)
    XCTAssertEqual(receipt.caption.state, .hidden)
    XCTAssertEqual(receipt.superimpose.state, .hidden)
    inputAssertEqual(await branch.usage.gpuBytes, 0)
  }
  @OutputActor func testPiPHasTwoInFlightAndOnlyNewestPending() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = PiPGPUHold()
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let branch = PiPVideoBranch(
      output: output, captions: CaptionCoordinator(apply: { _ in }),
      composer: {
        try await YUVCaptionCompositor.make(
          outputBudget: $0, afterGPU: { await gate.hold() })
      })
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    for serial in 1...12 {
      await branch.offer(
        try media(
          UInt64(serial), time: 3 + Double(serial) / 100,
          catalog: catalog, timeline: timeline), scope: scope,
        captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
        catalog: catalog)
    }
    try await wait { await gate.count == 2 }
    let held = await branch.usage
    XCTAssertEqual(held.running, 2)
    XCTAssertEqual(held.pending, 1)
    XCTAssertLessThanOrEqual(held.yuvBytes, 64 * 1024 * 1024)
    XCTAssertLessThanOrEqual(held.gpuBytes, 128 * 1024 * 1024)
    XCTAssertGreaterThan(held.gpuBytes, 0)
    await gate.open()
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.contains { abs(CMTimeGetSeconds($0) - 3.12) < 0.0001 }
    }
    try await wait { await branch.usage.running == 0 }
    await branch.pump()
    guard case .available(let observed) = await branch.observation() else {
      XCTFail("No final PiP frame")
      return
    }
    XCTAssertEqual(observed.identity.sampleID?.serial, 12)
  }
  @OutputActor func testFailedCaptionRasterDropsPiPAndRetriesNextSample() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let fault = PiPRasterFault()
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(
      raster: { document, request, fonts in
        if fault.fails { throw PlaybackFailure.limit }
        return try await document.render(request: request, fonts: fonts)
      }, apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: captions)
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait { await branch.usage.running == 0 }
    XCTAssertTrue(backend.pipVideoPTS.isEmpty)
    fault.recover()
    await branch.offer(
      try media(2, time: 3.5, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    XCTAssertEqual(CMTimeGetSeconds(backend.pipVideoPTS[0]), 3.5)
  }
  @OutputActor func testStopAndEpochFlushInvalidateBothVideoBranches() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = PiPGPUHold()
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let branch = PiPVideoBranch(
      output: output, captions: CaptionCoordinator(apply: { _ in }),
      composer: {
        try await YUVCaptionCompositor.make(
          outputBudget: $0, afterGPU: { await gate.hold() })
      })
    await branch.setEnabled(true)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline),
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8),
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait { await gate.entered }
    let held = await branch.usage
    XCTAssertGreaterThan(held.gpuBytes, 0)
    await branch.invalidate(beforeGeneration: 5)
    let invalidated = await branch.usage
    XCTAssertEqual(invalidated.gpuBytes, held.gpuBytes)
    inputAssertTrue(await output.flush(at: .zero, epoch: 9))
    await gate.open()
    try await wait { await branch.usage.running == 0 }
    XCTAssertTrue(backend.pipVideoPTS.isEmpty)
    XCTAssertNil(backend.displayedSample)
    XCTAssertNil(backend.pipDisplayedSample)
    inputAssertEqual(await branch.usage.yuvBytes, 0)
  }

}

private actor PiPGPUHold {
  private var continuations: [CheckedContinuation<Void, Never>] = []
  var count: Int { continuations.count }
  private var opened = false
  private(set) var entered = false
  func hold() async {
    guard !opened else { return }
    entered = true
    await withCheckedContinuation { continuations.append($0) }
  }
  func open() {
    opened = true
    for continuation in continuations { continuation.resume() }
    continuations.removeAll()
  }
}

private final class PiPRasterFault: @unchecked Sendable {
  private let lock = NSLock()
  private var failure = true
  var fails: Bool { lock.withLock { failure } }
  func recover() { lock.withLock { failure = false } }
}

extension PiPOutputTests {
  @OutputActor func testCompletedBackpressuredJobsReturnSlotsOnConfigurationFlush() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.pipVideoResult = .backpressure
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let counter = PiPGPUCompletions()
    let branch = PiPVideoBranch(
      output: output, captions: CaptionCoordinator(apply: { _ in }),
      composer: {
        try await YUVCaptionCompositor.make(
          outputBudget: $0, afterGPU: { await counter.finished() })
      })
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    for serial in 1...2 {
      await branch.offer(
        try media(
          UInt64(serial), time: 3 + Double(serial) / 10,
          catalog: catalog, timeline: timeline), scope: scope,
        captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
        catalog: catalog)
    }
    try await wait {
      let count = await counter.count
      let bytes = await branch.usage.gpuBytes
      return count == 2 && bytes == 0
    }
    try await Task.sleep(for: .milliseconds(20))
    await branch.configurationChanged()
    backend.pipVideoResult = .accepted
    await branch.offer(
      try media(3, time: 3.4, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
  }
  @OutputActor func testPiPOwnedFramesRecoverAfterRouteEpochFlush() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: captions)
    await branch.setEnabled(true)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline),
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8),
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    await branch.pump()
    inputAssertTrue(await output.flush(at: .zero, epoch: 9))
    await branch.recover(
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 9),
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog,
      videoRevision: 0, position: .zero)
    await branch.recover(
      scope: PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 9),
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog,
      videoRevision: 0, position: .zero)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 2
    }
    await branch.pump()
    guard case .available(let observed) = await branch.observation() else {
      XCTFail("PiP lost route recovery")
      return
    }
    XCTAssertEqual(observed.identity.scope.epoch, 9)
    XCTAssertEqual(observed.identity.sampleID?.serial, 1)
    let receipt = await captions.information(
      output: .pictureInPicture, scope: CaptionScope(generation: 4, revision: 0))
    XCTAssertEqual(receipt.identity, observed.identity)
    XCTAssertEqual(receipt.caption.state, .available)
    XCTAssertEqual(receipt.superimpose.state, .available)
  }
  @OutputActor func testPausedCaptionConfigurationRerendersOwnedUnburnedFrame() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: captions)
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline), scope: scope,
      captionScope: CaptionScope(generation: 4, revision: 0), timeline: timeline,
      catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    await branch.freeze()
    backend.currentTime = CMTime(seconds: 100, preferredTimescale: 600)
    _ = await captions.setSettings(CaptionSettings(visible: false), plane: .caption)
    _ = await captions.setSettings(CaptionSettings(visible: false), plane: .superimpose)
    await branch.recover(
      scope: scope, captionScope: CaptionScope(generation: 4, revision: 1),
      timeline: timeline, catalog: catalog, videoRevision: 0, position: backend.currentTime,
      force: true, stationary: true)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 2
    }
    await branch.pump()
    guard case .available(let observed) = await branch.observation() else {
      XCTFail("No redraw")
      return
    }
    XCTAssertEqual(observed.identity.sampleID?.serial, 1)
    let receipt = await captions.information(
      output: .pictureInPicture, scope: CaptionScope(generation: 4, revision: 1))
    XCTAssertEqual(receipt.caption.state, .hidden)
    XCTAssertEqual(receipt.superimpose.state, .hidden)
  }

  @OutputActor func testEnablingPiPWhileRecordingPausedSeedsOneAlreadyDecodedFrame() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: { FakeMediaWorker(kinds: [.video], sourceScopedIdentities: true) })
    let catalog = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    let generation = await session.generation
    let sample = try ImageSamples.video()
    let media = OwnedMedia(
      sample: sample, kind: .video, trackID: try XCTUnwrap(catalog.tracks.first?.id),
      nativeEpoch: 0,
      formatID: 1, bytes: 12288, workerGeneration: generation,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0))
    _ = await session.receive(.media(media, generation: generation))
    try await session.play()
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: 1, timescale: 1), decodeTimeStamp: .invalid)
    var future: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: nil, sampleBuffer: sample,
        sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleBufferOut: &future),
      noErr)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try XCTUnwrap(future), kind: .video,
          trackID: try XCTUnwrap(catalog.tracks.first?.id), nativeEpoch: 0, formatID: 1,
          bytes: 12288,
          workerGeneration: generation,
          sampleID: VideoSampleIdentity(serial: 2, decodedFrameSerial: 2, outputIndex: 0)),
        generation: generation))
    await session.pause()
    let before = await session.observation()
    await session.setPictureInPictureEnabled(true)
    try await wait { !backend.pipVideoPTS.isEmpty }
    XCTAssertEqual(backend.pipVideoPTS.first, .zero)
    let displayed = try XCTUnwrap(backend.pipDisplayedSample)
    let attachments =
      CMSampleBufferGetSampleAttachmentsArray(displayed, createIfNecessary: false)
      as? [[String: Any]]
    XCTAssertEqual(
      attachments?.first?[kCMSampleAttachmentKey_DisplayImmediately as String] as? Bool, true)
    let after = await session.observation()
    XCTAssertEqual(after.videoFrames, before.videoFrames)
    XCTAssertEqual(after.audioSamples, before.audioSamples)
    XCTAssertEqual(after.generation, before.generation)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }

  @OutputActor func testMovingObservationAfterStationaryResume() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onPiPVideoSample = { backend.pipDisplayedSample = $0 }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let captions = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: captions)
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    let captionScope = CaptionScope(generation: 4, revision: 0)
    await branch.offer(
      try media(1, time: 3, catalog: catalog, timeline: timeline),
      scope: scope, captionScope: captionScope, timeline: timeline, catalog: catalog,
      stationary: true)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 1
    }
    await branch.recover(
      scope: scope, captionScope: captionScope, timeline: timeline,
      catalog: catalog, videoRevision: 0, position: backend.currentTime)
    await branch.offer(
      try media(2, time: 3.5, catalog: catalog, timeline: timeline),
      scope: scope, captionScope: captionScope, timeline: timeline, catalog: catalog)
    try await wait {
      await branch.pump()
      return backend.pipVideoPTS.count == 2
    }
    guard case .available(let observed) = await branch.observation() else {
      XCTFail("Moving sample was submitted/displayed but observation stayed on frozen sample")
      return
    }
    XCTAssertEqual(observed.identity.sampleID?.serial, 2)
  }

}
private actor PiPGPUCompletions {
  private(set) var count = 0
  func finished() { count += 1 }
}
