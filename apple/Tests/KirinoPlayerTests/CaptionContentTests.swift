import CoreMedia
import KirinoAppleBridge
// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class CaptionContentTests: XCTestCase, @unchecked Sendable {
  func testProfileCContentRemainsAvailableWithoutRendering() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-oneseg")
    let track = try XCTUnwrap(catalog.tracks.first { $0.kind == .caption })
    XCTAssertEqual(track.captionProfile, .profileC)
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let at = PlaybackTime(value: 1500, timescale: 1000)
    let content = projector.select(
      timeline: timeline, catalog: catalog, at: at,
      settings: [.caption: .init(visible: false)], revisions: [:])
    XCTAssertEqual(content.caption.state, .available)
    XCTAssertEqual(content.caption.text, "亜")
    XCTAssertEqual(content.caption.language, "jpn")
    XCTAssertEqual(timeline.stats.fed, 3)
    let document = try XCTUnwrap(
      timeline.select(
        component: track.id, plane: .caption,
        at: at, settings: .init(), revision: 1))
    var request = KirinoCaptionRenderRequest()
    request.width = 640
    request.height = 360
    let image = try await document.render(request: request, fonts: .init())
    XCTAssertFalse(image.regions.isEmpty)
    let cleared = projector.select(
      timeline: timeline, catalog: catalog,
      at: PlaybackTime(value: 2700, timescale: 1000), settings: [:], revisions: [:])
    XCTAssertEqual(cleared.caption.state, .absent)
  }
  func testSamePIDProfileChangeDiscardsOldDRCSAndDocuments() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(
      "p5-oneseg-transition")
    let track = try XCTUnwrap(catalog.tracks.first { $0.kind == .caption })
    XCTAssertEqual(track.transport.tsInformation?.pid, 0x130)
    XCTAssertEqual(track.captionProfile, .profileC)
    let store = try XCTUnwrap(timeline.stores.first)
    XCTAssertEqual(store.config.profile, KIRINO_CAPTION_PROFILE_C)
    let document = try XCTUnwrap(
      timeline.select(
        component: track.id, plane: .caption,
        at: PlaybackTime(value: 2500, timescale: 1000), settings: .init(), revision: 1))
    XCTAssertEqual(document.text, "亜")
    XCTAssertTrue(document.textComplete)
    let old = try XCTUnwrap(
      timeline.select(
        component: track.id, plane: .caption,
        at: PlaybackTime(value: 1500, timescale: 1000), settings: .init(), revision: 0))
    XCTAssertNotEqual(old.state, .available)
  }

  func testReplacementStoreDoesNotReuseOldCaptionContent() async throws {
    let (old, new) = try await CaptionSelectionTests.fixtureProfileTransition()
    XCTAssertEqual(
      old.1.tracks.first { $0.kind == .caption }?.id,
      new.1.tracks.first { $0.kind == .caption }?.id)
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let time = PlaybackTime(value: 1500, timescale: 1000)
    let first = projector.select(
      timeline: old.0, catalog: old.1, at: time, settings: [:], revisions: [:])
    XCTAssertEqual(first.caption.state, .available)
    let second = projector.select(
      timeline: new.0, catalog: new.1, at: time, settings: [:], revisions: [:])
    XCTAssertEqual(second.caption.text, "亜")
    XCTAssertTrue(second.caption.textComplete)
  }
  func testHiddenContentSelectsBothPlanesWithoutRasterAndIgnoresDisplaySettings() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let time = PlaybackTime(value: 3000, timescale: 1000)
    var settings = CaptionSettings(visible: false)
    let first = projector.select(
      timeline: timeline, catalog: catalog, at: time,
      settings: [.caption: settings, .superimpose: settings], revisions: [:])
    XCTAssertEqual(first.caption.state, .available)
    XCTAssertEqual(first.superimpose.state, .available)
    XCTAssertFalse(try XCTUnwrap(first.caption.text).isEmpty)
    XCTAssertEqual(first.caption.language, "jpn")
    XCTAssertEqual(first.caption.component?.sourceID, catalog.sourceID)
    settings.visible = true
    settings.fonts = .init(families: ["Unavailable font"])
    let next = projector.select(
      timeline: timeline, catalog: catalog, at: time,
      settings: [.caption: settings, .superimpose: settings], revisions: [:])
    XCTAssertEqual(first.caption, next.caption)
    XCTAssertEqual(first.superimpose, next.superimpose)
    XCTAssertEqual(projector.materializations, 2)
  }
  func testFutureProjectionDoesNotDestroyCurrentContentAndClearIsAbsent() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-clearing")
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let current = PlaybackTime(value: 1500, timescale: 1000)
    let before = projector.select(
      timeline: timeline, catalog: catalog, at: current, settings: [:], revisions: [:])
    _ = try timeline.select(
      component: XCTUnwrap(before.caption.component), plane: .caption,
      at: PlaybackTime(value: 3000, timescale: 1000), settings: .init(), revision: 0)
    let after = projector.select(
      timeline: timeline, catalog: catalog, at: current, settings: [:], revisions: [:])
    XCTAssertEqual(before.caption, after.caption)
    XCTAssertEqual(before.caption.state, .available)
    let clear = projector.select(
      timeline: timeline, catalog: catalog,
      at: PlaybackTime(value: 2600, timescale: 1000), settings: [:], revisions: [:])
    XCTAssertEqual(clear.caption.state, .absent)
  }
  func testDRCSUnknownEndTimingAndMissingLanguageRemainTyped() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-drcs")
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let value = projector.select(
      timeline: timeline, catalog: catalog, at: time, settings: [:], revisions: [:])
    XCTAssertEqual(value.caption.state, .available)
    XCTAssertFalse(value.caption.textComplete)
    XCTAssertFalse(value.caption.end.valid)
    XCTAssertTrue(value.caption.start.valid)
    XCTAssertTrue(value.caption.startLower.valid)
    XCTAssertTrue(value.caption.startUpper.valid)
    XCTAssertNotNil(value.caption.timeBasis)
    let missing = projector.select(
      timeline: timeline, catalog: catalog, at: time,
      settings: [.caption: .init(language: .tag(4))], revisions: [.caption: 1])
    XCTAssertEqual(missing.caption.state, .pending)
    XCTAssertEqual(missing.caption.languageTag, 4)
    XCTAssertEqual(missing.caption.selectionRevision, 1)
  }
  func testMetadataCopiesRemainBounded() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let projector = CaptionContentProjector(limits: PlaybackLimits(maxCaptionDocumentBytes: 1))
    let value = projector.select(
      timeline: timeline, catalog: catalog,
      at: PlaybackTime(value: 3000, timescale: 1000), settings: [:], revisions: [:])
    XCTAssertEqual(value.caption.state, .failed)
    XCTAssertEqual(value.caption.failure, .limit)
    XCTAssertNil(value.caption.text)
  }
  func testSharedQuotaFailureRetriesOnlyAfterCapacityImproves() async throws {
    let limits = PlaybackLimits(maxCaptionSnapshots: 2)
    let budget = try XCTUnwrap(CaptionBudget(limits: limits))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(budget: budget)
    let projector = CaptionContentProjector(limits: limits, budget: budget)
    var reservation: OpaquePointer?
    XCTAssertEqual(
      kirino_caption_budget_reserve_metadata(budget.native, 256, &reservation), KIRINO_OK)
    let held = try XCTUnwrap(reservation)
    let time = PlaybackTime(value: 1500, timescale: 1000)
    let limited = projector.select(
      timeline: timeline, catalog: catalog, at: time, settings: [:], revisions: [:])
    XCTAssertEqual(limited.caption.failure, .limit)
    XCTAssertFalse(projector.retryIfCapacityImproved())
    kirino_caption_metadata_reservation_release(held)
    XCTAssertTrue(projector.retryIfCapacityImproved())
    XCTAssertFalse(projector.retryIfCapacityImproved())
    let recovered = projector.select(
      timeline: timeline, catalog: catalog, at: time, settings: [:], revisions: [:])
    XCTAssertEqual(recovered.caption.state, .available)
    XCTAssertLessThanOrEqual(budget.usage.peak_snapshots, 2)
    XCTAssertEqual(budget.usage.images, 0)
  }
  func testContentCursorAvoidsSnapshotSelectionBetweenSubsecondBoundaries() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-clearing")
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let store = try XCTUnwrap(timeline.stores.first)
    let baseline = kirino_apple_captions_stats(store.native).selections
    var tokens: [UInt64] = []
    for (index, sample) in [1000, 1399, 1400, 1500, 1999, 2000, 2200, 2500, 2600].enumerated() {
      let time = PlaybackTime(value: Int64(sample), timescale: 1000)
      timeline.advance(at: time)
      let token = CaptionContentProjector.observationRevision(
        timeline: timeline, catalog: catalog,
        at: time, settings: [:], revisions: [:], expectedNativeEpoch: store.config.epoch)
      tokens.append(token)
      let value = projector.select(
        timeline: timeline, catalog: catalog, at: time, settings: [:], revisions: [:])
      XCTAssertEqual(value.caption.state, sample < 1400 || sample >= 2500 ? .absent : .available)
      if index == 1 { XCTAssertEqual(tokens[0], token) }
      if index == 3 || index == 4 { XCTAssertEqual(tokens[2], token) }
    }
    XCTAssertEqual(kirino_apple_captions_stats(store.native).selections - baseline, 4)
    XCTAssertNotEqual(tokens[1], tokens[2])
    XCTAssertNotEqual(tokens[4], tokens[5])
    XCTAssertNotEqual(tokens[6], tokens[7])
    XCTAssertEqual(tokens[7], tokens[8])
  }
  func testExhaustedCapacityDoesNotSelectAgainUntilRealCapacityRetry() async throws {
    let limits = PlaybackLimits(maxCaptionSnapshots: 2)
    let budget = try XCTUnwrap(CaptionBudget(limits: limits))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(budget: budget)
    let store = try XCTUnwrap(timeline.stores.first)
    let projector = CaptionContentProjector(limits: limits, budget: budget)
    var held: OpaquePointer?
    XCTAssertEqual(kirino_caption_budget_reserve_metadata(budget.native, 256, &held), KIRINO_OK)
    let reservation = try XCTUnwrap(held)
    let baseline = kirino_apple_captions_stats(store.native).selections
    for sample in 1500..<1550 {
      let time = PlaybackTime(value: Int64(sample), timescale: 1000)
      timeline.advance(at: time)
      let value = projector.select(
        timeline: timeline, catalog: catalog, at: time, settings: [:], revisions: [:])
      XCTAssertEqual(value.caption.failure, .limit)
      XCTAssertFalse(projector.retryIfCapacityImproved())
    }
    XCTAssertEqual(kirino_apple_captions_stats(store.native).selections - baseline, 1)
    kirino_caption_metadata_reservation_release(reservation)
    XCTAssertTrue(projector.retryIfCapacityImproved())
    let recovered = projector.select(
      timeline: timeline, catalog: catalog,
      at: PlaybackTime(value: 1550, timescale: 1000), settings: [:], revisions: [:])
    XCTAssertEqual(recovered.caption.state, .available)
    XCTAssertEqual(kirino_apple_captions_stats(store.native).selections - baseline, 2)
  }
  func testTwoSnapshotSlotsReplaceOwnedProjectionWithoutTransientLimit() async throws {
    let limits = PlaybackLimits(maxCaptionSnapshots: 2)
    let budget = try XCTUnwrap(CaptionBudget(limits: limits))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(budget: budget)
    let projector = CaptionContentProjector(limits: limits, budget: budget)
    XCTAssertEqual(
      projector.select(
        timeline: timeline, catalog: catalog,
        at: PlaybackTime(value: 1500, timescale: 1000), settings: [:], revisions: [:]
      ).caption.text, "Ａ")
    XCTAssertEqual(
      projector.select(
        timeline: timeline, catalog: catalog,
        at: PlaybackTime(value: 2200, timescale: 1000), settings: [:], revisions: [:]
      ).caption.text, "Ｂ")
    XCTAssertLessThanOrEqual(budget.usage.peak_snapshots, 2)
  }
  func testCachedProjectionRejectsDifferentCatalogAcquisition() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline()
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let position = PlaybackTime(value: 1500, timescale: 1000)
    XCTAssertEqual(
      projector.select(
        timeline: timeline, catalog: catalog, at: position,
        settings: [:], revisions: [:]
      ).caption.state, .available)
    let foreign = PlaybackCatalog(
      serviceID: catalog.serviceID, tracks: catalog.tracks,
      capabilities: catalog.capabilities, tsServiceID: catalog.tsServiceID,
      revision: catalog.revision,
      observation: AcquisitionIdentity(
        source: catalog.sourceID,
        acquisitionEpoch: catalog.observation.acquisitionEpoch &+ 1))
    let result = projector.select(
      timeline: timeline, catalog: foreign, at: position, settings: [:], revisions: [:])
    XCTAssertEqual(result.caption.state, .pending)
    XCTAssertNil(result.caption.text)
  }
  func testRetainedFrozenTimelineDoesNotKeepUnneededCopiedMetadataLease() async throws {
    let budget = try XCTUnwrap(CaptionBudget(limits: PlaybackLimits()))
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(
      "p5-metadata-selection", budget: budget)
    let projector = CaptionContentProjector(limits: PlaybackLimits(), budget: budget)
    let position = PlaybackTime(value: 1500, timescale: 1000)
    let frozen: FrozenCaptionContent = {
      let planes = projector.select(
        timeline: timeline, catalog: catalog, at: position, settings: [:], revisions: [:])
      return FrozenCaptionContent(
        timeline: timeline, catalog: catalog,
        snapshot: .init(
          provenance: nil, clock: .paused, position: position, revision: 0,
          caption: planes.caption, superimpose: planes.superimpose))
    }()
    projector.reset()
    XCTAssertEqual(budget.usage.snapshots, 0)
    XCTAssertEqual(
      frozen.planes(
        projector: projector,
        settings: [.caption: .init(visible: false, language: .tag(1))], revisions: [.caption: 1]
      ).caption.language, "eng")
  }
  func testFrozenUnavailableTimelineReturnsPendingForChangedSelection() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline()
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let position = PlaybackTime(value: 1500, timescale: 1000)
    let planes = projector.select(
      timeline: timeline, catalog: catalog, at: position, settings: [:], revisions: [:])
    let frozen = FrozenCaptionContent(
      timeline: nil, catalog: catalog,
      snapshot: .init(
        provenance: nil, clock: .paused, position: position, revision: 0,
        caption: planes.caption, superimpose: planes.superimpose))
    XCTAssertEqual(
      frozen.planes(projector: projector, settings: [:], revisions: [:]).caption.text, "Ａ")
    let changed = frozen.planes(
      projector: projector,
      settings: [.caption: .init(visible: false, language: .tag(1))], revisions: [.caption: 1])
    XCTAssertEqual(changed.caption.state, .pending)
    XCTAssertNil(changed.caption.text)
    XCTAssertEqual(changed.caption.languageTag, 1)
    XCTAssertEqual(changed.caption.selectionRevision, 1)
  }
  func testFrozenTimelineReselectsBilingualAndComponentMetadata() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline(
      "p5-metadata-selection")
    let projector = CaptionContentProjector(limits: PlaybackLimits())
    let position = PlaybackTime(value: 1500, timescale: 1000)
    let planes = projector.select(
      timeline: timeline, catalog: catalog, at: position, settings: [:], revisions: [:])
    XCTAssertEqual(planes.caption.text, "Ａ")
    let provenance = CaptionContentProvenance(
      sourceID: catalog.sourceID, observation: catalog.observation,
      generation: 1, epoch: 1, nativeEpoch: timeline.stores.first?.config.epoch)
    let frozen = FrozenCaptionContent(
      timeline: timeline, catalog: catalog,
      snapshot: .init(
        provenance: provenance, clock: .paused, position: position,
        revision: 0, caption: planes.caption, superimpose: planes.superimpose))
    var settings = CaptionSettings(visible: false, language: .tag(1))
    let english = frozen.planes(
      projector: projector, settings: [.caption: settings], revisions: [.caption: 1])
    XCTAssertEqual(english.caption.text, "Ｅ")
    XCTAssertEqual(english.caption.language, "eng")
    settings.component = .specified(
      try XCTUnwrap(catalog.tracks.last(where: { $0.kind == .caption })?.id))
    let component = frozen.planes(
      projector: projector, settings: [.caption: settings], revisions: [.caption: 2])
    XCTAssertEqual(component.caption.text, "Ｆ")
    XCTAssertEqual(
      component.caption.component, catalog.tracks.last(where: { $0.kind == .caption })?.id)
    XCTAssertEqual(frozen.provenance, provenance)
    XCTAssertEqual(planes.caption.text, "Ａ")
  }
  func testObservationCoalescesContentAndIgnoresClockSampling() throws {
    let scope = InformationScope(sourceID: nil, generation: 0, epoch: 0, acquisitionEpoch: 0)
    var state = InformationObservationState()
    let id = try state.register(interests: [.captionContent], scope: scope)
    let first = CaptionContentSnapshot(
      provenance: nil, clock: .paused, position: .invalid,
      revision: 0, caption: .init(state: .unobserved), superimpose: .init(state: .unobserved))
    state.commit(scope: scope, values: [.captionContent(first)])
    XCTAssertEqual(try state.take(id: id)?.values.count, 1)
    let sampled = CaptionContentSnapshot(
      provenance: nil, clock: .paused,
      position: PlaybackTime(value: 10, timescale: 1), revision: 0,
      caption: first.caption, superimpose: first.superimpose)
    state.commit(scope: scope, values: [.captionContent(sampled)])
    XCTAssertNil(try state.take(id: id))
    XCTAssertEqual(state.retainedDomainCount, 1)
  }
}

extension CaptionContentTests {
  @OutputActor func testHiddenSessionUpdatesAtCommonClockAndPresentationChangesAreSilent()
    async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setCaptionsVisible(false)
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-clearing.ts"))))
    try await session.play()
    backend.currentTime = CMTime(value: 1500, timescale: 1000)
    var current = await session.captionContent()
    var deadline = ContinuousClock.now + .seconds(3)
    while current.caption.state != .available && ContinuousClock.now < deadline {
      await Task.yield()
      current = await session.captionContent()
    }
    XCTAssertEqual(current.caption.state, .available)
    XCTAssertNotNil(current.caption.text)
    let observation = try await session.observeInformation([.captionContent])
    var iterator = observation.makeAsyncIterator()
    guard case .captionContent(let baseline) = try await iterator.next()?.values.first else {
      await observation.cancel()
      await session.stop()
      return XCTFail("missing hidden baseline")
    }
    XCTAssertEqual(baseline.caption.text, current.caption.text)
    let before = await session.informationWorkStatistics.committedValues
    try await session.setCaptionSettings(
      .init(visible: true, fonts: .init(families: ["Unavailable"])), for: .caption)
    await session.setVideoFit(.fill)
    // Keep the data current while geometry/font/visibility invalidations settle.
    try await Task.sleep(for: .milliseconds(80))
    let unchanged = await session.captionContent()
    XCTAssertEqual(unchanged.caption, current.caption)
    inputAssertEqual(await session.informationWorkStatistics.committedValues, before)
    await session.setCaptionsVisible(false)
    backend.currentTime = CMTime(value: 2600, timescale: 1000)
    deadline = ContinuousClock.now + .seconds(3)
    current = await session.captionContent()
    while current.caption.state != .absent && ContinuousClock.now < deadline {
      await Task.yield()
      current = await session.captionContent()
    }
    XCTAssertEqual(current.caption.state, .absent)
    guard case .captionContent(let cleared) = try await iterator.next()?.values.first else {
      await observation.cancel()
      await session.stop()
      return XCTFail("missing clear change")
    }
    XCTAssertEqual(cleared.caption.state, .absent)
    let usage = await session.captionResourceUsage()
    XCTAssertEqual(usage.images, 0)
    XCTAssertEqual(usage.imageBytes, 0)
    XCTAssertEqual(usage.runningJobs, 0)
    XCTAssertEqual(usage.pendingJobs, 0)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testLivePauseKeepsExplicitFrozenAcquisitionProvenanceAndNewSourceIsPending()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: {
        FakeMediaWorker(
          kinds: [.audio], finite: false, seekable: false, sourceScopedIdentities: true)
      })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    try await session.play()
    let before = await session.captionContent()
    await session.pause()
    let paused = await session.captionContent()
    XCTAssertTrue(paused.frozen)
    XCTAssertEqual(paused.clock, .paused)
    XCTAssertEqual(paused.provenance, before.provenance)
    XCTAssertEqual(paused.caption, before.caption)
    let observation = try await session.observeInformation([.captionContent])
    var iterator = observation.makeAsyncIterator()
    let delivery = try await iterator.next()
    XCTAssertNotEqual(delivery?.scope.generation, paused.provenance?.generation)
    guard case .captionContent(let frozen) = delivery?.values.first else {
      await observation.cancel()
      await session.stop()
      return XCTFail("missing frozen content")
    }
    XCTAssertTrue(frozen.frozen)
    XCTAssertEqual(frozen.provenance, paused.provenance)
    _ = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement.ts"))))
    let replacement = await session.captionContent()
    XCTAssertFalse(replacement.frozen)
    XCTAssertNotEqual(replacement.provenance?.sourceID, paused.provenance?.sourceID)
    XCTAssertEqual(replacement.caption.state, .pending)
    XCTAssertNil(replacement.caption.text)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testQueryAndSubscriptionHaveIndependentSourceScopeAndNoImageWork() async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: { FakeMediaWorker(kinds: [.audio], sourceScopedIdentities: true) })
    let observation = try await session.observeInformation([.captionContent])
    var iterator = observation.makeAsyncIterator()
    let initial = try await iterator.next()
    guard case .captionContent(let cold) = initial?.values.first else {
      return XCTFail("missing content baseline")
    }
    XCTAssertEqual(cold.caption.state, .unobserved)
    XCTAssertNil(cold.provenance)
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let prepared = await session.captionContent()
    XCTAssertEqual(prepared.caption.state, .pending)
    XCTAssertNotNil(prepared.provenance)
    await session.stop()
    let stopped = await session.captionContent()
    XCTAssertEqual(stopped.caption.state, .unobserved)
    XCTAssertNil(stopped.provenance)
    let latest = try await iterator.next()
    XCTAssertNil(latest?.scope.sourceID)
    guard case .captionContent(let latestContent) = latest?.values.first else {
      return XCTFail("missing stopped content")
    }
    XCTAssertEqual(latestContent, stopped)
    let usage = await session.captionResourceUsage()
    XCTAssertEqual(usage.imageBytes, 0)
    XCTAssertEqual(usage.images, 0)
    XCTAssertEqual(usage.runningJobs, 0)
    XCTAssertEqual(usage.pendingJobs, 0)
    await observation.cancel()
  }
  func testOldNativeEpochDoesNotReturnOldDocumentAndSnapshotOwnsItsText() async throws {
    var timeline: CaptionTimeline?
    let budget = try XCTUnwrap(CaptionBudget(limits: PlaybackLimits()))
    var fixture: (CaptionTimeline, PlaybackCatalog)? =
      try await CaptionSelectionTests.fixtureTimeline("p5-two-planes", budget: budget)
    timeline = fixture!.0
    let catalog = fixture!.1
    fixture = nil
    let projector = CaptionContentProjector(limits: PlaybackLimits(), budget: budget)
    let time = PlaybackTime(value: 3000, timescale: 1000)
    let snapshot = projector.select(
      timeline: timeline, catalog: catalog,
      at: time, settings: [:], revisions: [:])
    let oldText = snapshot.caption.text
    XCTAssertNotNil(oldText)
    let stale = projector.select(
      timeline: timeline, catalog: catalog,
      at: time, settings: [:], revisions: [:],
      expectedNativeEpoch: snapshot.caption.nativeEpoch &+ 1)
    XCTAssertEqual(stale.caption.state, .pending)
    projector.reset()
    timeline = nil
    XCTAssertEqual(budget.usage.snapshots, 2)
    XCTAssertEqual(budget.usage.images, 0)
    XCTAssertEqual(snapshot.caption.text, oldText)
    XCTAssertEqual(snapshot.caption.state, .available)
  }
  func testClockProgressDoesNotCreateContentRevisionButPauseDoes() {
    var session = CaptionContentSession()
    let plane = CaptionContentPlane(state: .absent)
    let first = session.snapshot(
      provenance: nil, clock: .running,
      position: PlaybackTime(value: 10, timescale: 1), caption: plane, superimpose: plane)
    let next = session.snapshot(
      provenance: nil, clock: .running,
      position: PlaybackTime(value: 11, timescale: 1), caption: plane, superimpose: plane)
    XCTAssertEqual(first.revision, next.revision)
    XCTAssertEqual(first, next)
    let paused = session.snapshot(
      provenance: nil, clock: .paused,
      position: next.position, caption: plane, superimpose: plane)
    XCTAssertGreaterThan(paused.revision, next.revision)
  }
}

extension CaptionContentTests {
  @OutputActor func testHiddenLivePauseReselectsLanguageAndComponentAndDeliversObservation()
    async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p5-metadata-selection.ts"))
    let server = try HTTPFixtureServer(.persistent, body: body)
    defer { server.stop() }
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    await session.setCaptionsVisible(false)
    let catalog = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    backend.currentTime = CMTime(value: 1500, timescale: 1000)
    let deadline = ContinuousClock.now + .seconds(3)
    var current = await session.captionContent()
    while current.caption.state != .available && ContinuousClock.now < deadline {
      await Task.yield()
      current = await session.captionContent()
    }
    XCTAssertEqual(current.caption.text, "Ａ")
    await session.pause()
    let paused = await session.captionContent()
    XCTAssertTrue(paused.frozen)
    XCTAssertEqual(paused.caption.text, "Ａ")
    let observation = try await session.observeInformation([.captionContent])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    var settings = CaptionSettings(visible: false, language: .tag(1))
    try await session.setCaptionSettings(settings, for: .caption)
    let english = await session.captionContent()
    XCTAssertTrue(english.frozen)
    XCTAssertEqual(english.caption.text, "Ｅ")
    XCTAssertEqual(english.caption.language, "eng")
    XCTAssertEqual(english.provenance, paused.provenance)
    guard let delivery = try await iterator.next(),
      case .captionContent(let delivered) = delivery.values.first
    else {
      await observation.cancel()
      await session.stop()
      return XCTFail("missing paused language delivery")
    }
    XCTAssertEqual(delivered.caption.text, "Ｅ")
    XCTAssertNotEqual(delivery.scope.generation, delivered.provenance?.generation)
    settings.component = .specified(
      try XCTUnwrap(catalog.tracks.last(where: { $0.kind == .caption })?.id))
    try await session.setCaptionSettings(settings, for: .caption)
    let component = await session.captionContent()
    XCTAssertEqual(component.caption.text, "Ｆ")
    XCTAssertEqual(component.provenance, paused.provenance)
    guard case .captionContent(let changed) = try await iterator.next()?.values.first else {
      await observation.cancel()
      await session.stop()
      return XCTFail("missing paused component delivery")
    }
    XCTAssertEqual(changed.caption.text, "Ｆ")
    let usage = await session.captionResourceUsage()
    XCTAssertEqual(usage.images, 0)
    XCTAssertEqual(usage.runningJobs, 0)
    await observation.cancel()
    await session.stop()
  }
}
