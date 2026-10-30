// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class CaptionResourceTests: XCTestCase, @unchecked Sendable {
  func testCallerRetainRejectsNewWorkWithoutInvalidation() async throws {
    let budget = try XCTUnwrap(CaptionBudget(limits: PlaybackLimits(maxCaptionImages: 1)))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(budget: budget)
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: .caption))
    let doc = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption,
        at: PlaybackTime(value: 3000, timescale: 1000), settings: CaptionSettings(),
        revision: 1))
    var root: CaptionImage? = try await doc.render(
      request: CaptionTarget(pixelWidth: 960, pixelHeight: 540).request, fonts: .init())
    var retainedPixels: CGImage? = try XCTUnwrap(root?.regions.first?.image)
    let original = try XCTUnwrap(retainedPixels?.dataProvider?.data) as Data
    root = nil
    XCTAssertEqual(budget.usage.images, 1)
    XCTAssertGreaterThan(budget.usage.image_bytes, 0)
    do {
      _ = try await doc.render(
        request: CaptionTarget(pixelWidth: 960, pixelHeight: 540).request, fonts: .init())
      XCTFail("caller image must retain its charge")
    } catch { XCTAssertEqual(error as? PlaybackFailure, .limit) }
    XCTAssertEqual(retainedPixels?.dataProvider?.data as Data?, original)
    retainedPixels = nil
    XCTAssertEqual(budget.usage.images, 0)
    let recovered = try await doc.render(
      request: CaptionTarget(pixelWidth: 960, pixelHeight: 540).request, fonts: .init())
    XCTAssertFalse(recovered.regions.isEmpty)
    XCTAssertLessThanOrEqual(budget.usage.peak_images, 1)
  }
  func testFailureRetriesOnlyAfterCapacityOrRevisionChange() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline()
    let calls = CaptionAttemptCounter()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { _, _, _ in
        await calls.increment()
        throw PlaybackFailure.limit
      }, apply: { await recorder.append($0) })
    let scope = CaptionScope(generation: 1, revision: 1)
    let time = PlaybackTime(value: 3000, timescale: 1000)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    let deadline = ContinuousClock.now + .seconds(2)
    while await recorder.results.count < 2 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let initial = await calls.count
    for _ in 0..<100 {
      await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    }
    for _ in 0..<100 { await Task.yield() }
    inputAssertEqual(await calls.count, initial)
    try await coordinator.setTarget(
      CaptionTarget(pixelWidth: 1280, pixelHeight: 720), output: .normal)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    let retryDeadline = ContinuousClock.now + .seconds(2)
    while await calls.count <= initial && ContinuousClock.now < retryDeadline {
      await Task.yield()
    }
    inputAssertEqual(await calls.count, initial + 1)
    let settleDeadline = ContinuousClock.now + .seconds(2)
    while await coordinator.jobUsage.running > 0 && ContinuousClock.now < settleDeadline {
      await Task.yield()
    }
    let jobs = await coordinator.jobUsage
    XCTAssertEqual(jobs.running, 0)
    XCTAssertEqual(jobs.pending, 0)
  }
}
private actor CaptionAttemptCounter {
  var count = 0
  func increment() { count += 1 }
}

extension CaptionResourceTests {
  func testExpiredIntervalRejectsInFlightImage() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-expiring")
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let scope = CaptionScope(generation: 1, revision: 1)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: PlaybackTime(value: 2050, timescale: 1000),
      scope: scope)
    let deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 1 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 1)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: PlaybackTime(value: 2200, timescale: 1000),
      scope: scope)
    await gate.release()
    let settled = ContinuousClock.now + .seconds(2)
    while await coordinator.jobUsage.running > 0 && ContinuousClock.now < settled {
      await Task.yield()
    }
    let results = await recorder.results.filter { $0.key.plane == .caption }
    XCTAssertEqual(results.last?.state, .absent)
    XCTAssertFalse(results.contains { $0.state == .available })
  }
}

extension CaptionResourceTests {
  func testCapacityReleaseRetriesLatestOnce() async throws {
    let budget = try XCTUnwrap(CaptionBudget(limits: PlaybackLimits(maxCaptionImages: 1)))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(budget: budget)
    let id = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: .caption))
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let doc = try XCTUnwrap(
      timeline.select(
        component: id, plane: .caption, at: time, settings: CaptionSettings(), revision: 1))
    var held: CaptionImage? = try await doc.render(
      request: CaptionTarget(pixelWidth: 960, pixelHeight: 540).request, fonts: .init())
    XCTAssertNotNil(held)
    let calls = CaptionAttemptCounter()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      budget: budget,
      raster: { doc, request, fonts in
        await calls.increment()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let scope = CaptionScope(generation: 1, revision: 1)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    var deadline = ContinuousClock.now + .seconds(2)
    while !(await recorder.results.contains { $0.failure == .limit })
      && ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertEqual(await calls.count, 1)
    for _ in 0..<30 {
      await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    }
    inputAssertEqual(await calls.count, 1)
    held = nil
    deadline = ContinuousClock.now + .seconds(2)
    while !(await recorder.results.contains { $0.state == .available })
      && ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertTrue(await recorder.results.contains { $0.state == .available })
    inputAssertEqual(await calls.count, 2)
    for _ in 0..<30 {
      await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    }
    inputAssertEqual(await calls.count, 2)
  }
  func testTenThousandResizesKeepOnlyLatestPendingAndBoundedOwners() async throws {
    let limits = PlaybackLimits(maxCaptionImages: 8)
    let budget = try XCTUnwrap(CaptionBudget(limits: limits))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(
      "p5-two-planes", budget: budget)
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      budget: budget,
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let scope = CaptionScope(generation: 1, revision: 1)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    var deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 2 && ContinuousClock.now < deadline { await Task.yield() }
    for index in 0..<10000 {
      let width = [640, 960, 1280][index % 3]
      try await coordinator.setTarget(
        CaptionTarget(pixelWidth: Int32(width), pixelHeight: Int32(width * 9 / 16)),
        output: .normal)
      await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    }
    let queued = await coordinator.jobUsage
    XCTAssertEqual(queued.running, 2)
    XCTAssertEqual(queued.pending, 2)
    try await coordinator.setTarget(
      CaptionTarget(pixelWidth: 3840, pixelHeight: 2160), output: .normal)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(3)
    while await gate.count < 4 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 4)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(3)
    while await coordinator.jobUsage.running > 0 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let jobs = await coordinator.jobUsage
    XCTAssertEqual(jobs.running, 0)
    XCTAssertEqual(jobs.pending, 0)
    let results = await recorder.results
    XCTAssertEqual(results.count, 2)
    XCTAssertTrue(results.allSatisfy { $0.image?.size == CGSize(width: 3840, height: 2160) })
    let usage = budget.usage
    XCTAssertLessThanOrEqual(usage.peak_document_bytes, limits.maxCaptionDocumentBytes)
    XCTAssertLessThanOrEqual(usage.peak_snapshots, limits.maxCaptionSnapshots)
    XCTAssertLessThanOrEqual(usage.peak_image_bytes, limits.maxCaptionImageBytes)
    XCTAssertLessThanOrEqual(usage.peak_images, limits.maxCaptionImages)
  }
}

extension CaptionResourceTests {
  @OutputActor func testLivePauseFreezesBothAppliedPlanesAndAllowsHide() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p5-two-planes.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.onVideoSample = { [weak backend] sample in
      if let backend,
        backend.displayedSample == nil
          || CMTimeCompare(
            CMSampleBufferGetPresentationTimeStamp(sample), backend.currentTime) <= 0
      {
        backend.displayedSample = sample
      }
    }
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let attempts = CaptionReconnectAttempts()
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(
          HTTPRequest(url: server.url, kind: .live, headers: { try await attempts.headers() })
        )))
    try await session.selectAudio(.disabled)
    try await session.play()
    backend.currentTime = CMTime(value: 2, timescale: 1)
    let generation = await session.generation
    let selection = await session.videoSelectionSnapshot
    let frame = try FrozenPresentationTests.frame(value: 40, pts: 2)
    CVBufferSetAttachment(
      CMSampleBufferGetImageBuffer(frame.sample)!, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: generation)] as CFDictionary, .shouldPropagate)
    let video = OwnedMedia(
      sample: frame.sample, kind: .video, trackID: try XCTUnwrap(selection.appliedTrack),
      nativeEpoch: 1, formatID: frame.formatID, bytes: frame.bytes,
      videoRevision: selection.appliedRevision)
    _ = await session.receive(.media(video, generation: generation))
    let videoDeadline = ContinuousClock.now + .seconds(2)
    while backend.videoPTS.isEmpty && ContinuousClock.now < videoDeadline { await Task.yield() }
    XCTAssertFalse(backend.videoPTS.isEmpty)
    backend.displayedSample = frame.sample
    var before = await session.captionInformation()
    let deadline = ContinuousClock.now + .seconds(3)
    while (before.caption.state != .available || before.superimpose.state != .available)
      && ContinuousClock.now < deadline
    {
      await Task.yield()
      before = await session.captionInformation()
    }
    XCTAssertEqual(before.caption.state, .available)
    XCTAssertEqual(before.superimpose.state, .available)
    await session.pause()
    let frozen = await session.presentationInformation()
    XCTAssertTrue(frozen.frozen)
    XCTAssertNotNil(frozen.identity)
    let original = await session.captionInformation()
    XCTAssertEqual(original.caption.documentSerial, before.caption.documentSerial)
    XCTAssertEqual(original.superimpose.documentSerial, before.superimpose.documentSerial)
    try await session.setCaptionSettings(CaptionSettings(visible: false), for: .caption)
    var hidden = await session.captionInformation()
    let hideDeadline = ContinuousClock.now + .seconds(2)
    while hidden.caption.state != .hidden && ContinuousClock.now < hideDeadline {
      await Task.yield()
      hidden = await session.captionInformation()
    }
    XCTAssertEqual(hidden.caption.state, .hidden)
    XCTAssertNil(hidden.caption.image)
    XCTAssertEqual(hidden.superimpose.state, .available)
    XCTAssertEqual(hidden.superimpose.documentSerial, original.superimpose.documentSerial)
    let stillFrozen = await session.presentationInformation()
    XCTAssertEqual(stillFrozen.identity, frozen.identity)
    inputAssertEqual(await session.activeWorkers, 0)
    try await session.setCaptionSettings(CaptionSettings(), for: .caption)
    var shown = await session.captionInformation()
    let showDeadline = ContinuousClock.now + .seconds(2)
    while shown.caption.state != .available && ContinuousClock.now < showDeadline {
      await Task.yield()
      shown = await session.captionInformation()
    }
    XCTAssertEqual(shown.caption.state, .available)
    XCTAssertEqual(shown.caption.documentSerial, original.caption.documentSerial)
    XCTAssertEqual(shown.caption.text, original.caption.text)
    try await session.setCaptionResolution(.display)
    var geometryPending = await session.captionInformation()
    let pendingDeadline = ContinuousClock.now + .seconds(2)
    while geometryPending.caption.state != .pending && ContinuousClock.now < pendingDeadline {
      await Task.yield()
      geometryPending = await session.captionInformation()
    }
    XCTAssertEqual(geometryPending.caption.state, .pending)
    XCTAssertEqual(geometryPending.superimpose.state, .pending)
    XCTAssertNil(geometryPending.image)
    XCTAssertEqual(geometryPending.caption.documentSerial, original.caption.documentSerial)
    XCTAssertEqual(geometryPending.identity, frozen.identity)
    try await session.setCaptionResolution(.video)
    let videoRecoveryDeadline = ContinuousClock.now + .seconds(2)
    while geometryPending.caption.state != .available
      && ContinuousClock.now < videoRecoveryDeadline
    {
      await Task.yield()
      geometryPending = await session.captionInformation()
    }
    XCTAssertEqual(geometryPending.caption.image?.size, CGSize(width: 64, height: 48))
    XCTAssertEqual(geometryPending.caption.documentSerial, original.caption.documentSerial)
    let retained = shown
    try await session.setCaptionResolution(
      .fixed(CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)))
    var resized = await session.captionInformation()
    let resizeDeadline = ContinuousClock.now + .seconds(3)
    while resized.caption.image?.size != CGSize(width: 3840, height: 2160)
      && ContinuousClock.now < resizeDeadline
    {
      await Task.yield()
      resized = await session.captionInformation()
    }
    XCTAssertEqual(resized.caption.image?.size, CGSize(width: 3840, height: 2160))
    XCTAssertEqual(resized.caption.documentSerial, original.caption.documentSerial)
    XCTAssertEqual(retained.caption.image?.size, CGSize(width: 64, height: 48))
    XCTAssertEqual(resized.identity, frozen.identity)
    do {
      try await session.play()
      XCTFail("injected reconnect failure succeeded")
    } catch { XCTAssertEqual(error as? PlaybackFailure, .failed(code: 6)) }
    let failed = await session.captionInformation()
    XCTAssertEqual(failed.identity, frozen.identity)
    XCTAssertEqual(failed.caption.documentSerial, original.caption.documentSerial)
    backend.onVideoSample = nil
    try await session.play()
    let next = await session.inputCapabilities
    XCTAssertNotEqual(next?.sourceID, frozen.identity?.scope.sourceID)
    let waiting = await session.captionInformation()
    XCTAssertEqual(waiting.identity, frozen.identity)
    XCTAssertEqual(waiting.caption.documentSerial, original.caption.documentSerial)
    var fonts = CaptionFontSettings()
    fonts.families = ["Hiragino Maru Gothic ProN"]
    try await session.setCaptionSettings(CaptionSettings(fonts: fonts), for: .caption)
    let fontDeadline = ContinuousClock.now + .seconds(3)
    var changed = await session.captionInformation()
    while changed.caption.fontRevision == waiting.caption.fontRevision
      && ContinuousClock.now < fontDeadline
    {
      await Task.yield()
      changed = await session.captionInformation()
    }
    XCTAssertGreaterThan(changed.caption.fontRevision, waiting.caption.fontRevision)
    XCTAssertEqual(changed.identity, frozen.identity)
    XCTAssertEqual(changed.caption.documentSerial, original.caption.documentSerial)
    backend.onVideoSample = nil
    let nextGeneration = await session.generation
    let nextSelection = await session.videoSelectionSnapshot
    let newFrame = try FrozenPresentationTests.frame(value: 180, pts: 2)
    CVBufferSetAttachment(
      CMSampleBufferGetImageBuffer(newFrame.sample)!,
      "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: nextGeneration)] as CFDictionary, .shouldPropagate)
    let newVideo = OwnedMedia(
      sample: newFrame.sample, kind: .video,
      trackID: try XCTUnwrap(nextSelection.appliedTrack), nativeEpoch: 1,
      formatID: newFrame.formatID, bytes: newFrame.bytes,
      videoRevision: nextSelection.appliedRevision)
    let supplied = backend.videoPTS.count
    let supplyDeadline = ContinuousClock.now + .seconds(3)
    while backend.videoPTS.count == supplied && ContinuousClock.now < supplyDeadline {
      _ = await session.receive(.media(newVideo, generation: nextGeneration))
      await Task.yield()
    }
    XCTAssertGreaterThan(backend.videoPTS.count, supplied)
    inputAssertTrue(await session.presentationInformation().frozen)
    backend.displayedSample = newFrame.sample
    let handoffDeadline = ContinuousClock.now + .seconds(3)
    while await session.presentationInformation().frozen
      && ContinuousClock.now < handoffDeadline
    { await Task.yield() }
    let handoff = await session.presentationInformation()
    XCTAssertFalse(handoff.frozen)
    XCTAssertEqual(handoff.identity?.scope.sourceID, next?.sourceID)
    XCTAssertEqual(original.identity, frozen.identity)
    await session.stop()
  }
}

private actor CaptionReconnectAttempts {
  private var count = 0
  func headers() throws -> [String: String] {
    count += 1
    if count == 2 { throw PlaybackFailure.unsupported }
    return [:]
  }
}

extension CaptionResourceTests {
  func testInternalImageAdmissionSharesTwoDisplaySlotsAndWakesLatestPending() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let scope = CaptionScope(generation: 1, revision: 1)
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: .caption))
    let doc = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption, at: time, settings: .init(), revision: 0))
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let one = Task {
      try await coordinator.renderImage(
        document: doc, target: CaptionTarget(pixelWidth: 960, pixelHeight: 540),
        fonts: .init())
    }
    let two = Task {
      try await coordinator.renderImage(
        document: doc, target: CaptionTarget(pixelWidth: 960, pixelHeight: 540),
        fonts: .init())
    }
    var deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 2 && ContinuousClock.now < deadline { await Task.yield() }
    do {
      _ = try await coordinator.renderImage(
        document: doc, target: CaptionTarget(pixelWidth: 960, pixelHeight: 540),
        fonts: .init())
      XCTFail("third raster admitted")
    } catch { XCTAssertEqual(error as? PlaybackFailure, .limit) }
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    let blocked = await coordinator.jobUsage
    XCTAssertEqual(blocked.running, 2)
    XCTAssertEqual(blocked.pending, 2)
    await gate.release()
    _ = try await one.value
    _ = try await two.value
    deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 4 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 4)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await coordinator.jobUsage.running > 0 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(await recorder.results.count, 2)
    inputAssertEqual(await coordinator.jobUsage.running, 0)
  }
}

extension CaptionResourceTests {
  func testRichFixtureBothLanguageTagsSelectAndRaster() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("group2-captions")
    for plane in [CaptionPlane.caption, .superimpose] {
      let component = try XCTUnwrap(
        CaptionSettings().selectedComponent(in: catalog.tracks, plane: plane))
      for tag: UInt8 in [0, 1] {
        let doc = try XCTUnwrap(
          timeline.select(
            component: component, plane: plane,
            at: PlaybackTime(value: 12000, timescale: 1000),
            settings: CaptionSettings(language: .tag(tag)), revision: 1))
        XCTAssertEqual(doc.state, .available, "\(plane) tag\(tag)")
        _ = try await doc.render(
          request: CaptionTarget(pixelWidth: 3840, pixelHeight: 2160).request,
          fonts: .init())
      }
    }
  }
}
