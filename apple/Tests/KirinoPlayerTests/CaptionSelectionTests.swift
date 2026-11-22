import KirinoAppleBridge
// SPDX-License-Identifier: MPL-2.0
import XCTest

@testable import KirinoPlayer

final class CaptionSelectionTests: XCTestCase {
  private func selectionCatalog(_ tracks: [PlaybackTrack]) -> PlaybackCatalog {
    let source = tracks.first?.id.sourceID ?? PlaybackSourceID(value: 1)
    return PlaybackCatalog(
      serviceID: PlaybackServiceID(sourceID: source, value: 1), tracks: tracks,
      capabilities: InputCapabilitySnapshot(
        sourceID: source, revision: 1, finite: false, reopenable: true,
        byteLength: nil, byteSeek: .unavailable, timeSeek: .unavailable,
        knownTimeRange: nil,
        identityEvidence: InputIdentityEvidence(confidence: .uncertain, basis: .none),
        evidence: .unobserved))
  }
  func testProfileCTrackIsSelectable() {
    var native = KirinoMediaTrackView()
    native.kind = KIRINO_MEDIA_CAPTION
    native.codec = KIRINO_CODEC_ARIB_CAPTION
    native.caption_plane = KIRINO_CAPTION_PLANE_CAPTION
    native.caption_profile = KIRINO_CAPTION_PROFILE_C
    native.id.value = 7
    native.id.source.value = 1
    let track = PlaybackTrack(native)
    XCTAssertEqual(track.captionProfile, .profileC)
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog([track]), plane: .caption), track.id)
  }

  func testPlanesSelectComponentsAndTagsIndependently() throws {
    let caption = PlaybackTrack(
      id: .fixture(100), kind: .caption, codec: .b24, captionPlane: .caption)
    let superimpose = PlaybackTrack(
      id: .fixture(101), kind: .caption, codec: .b24, captionPlane: .superimpose)
    let tracks = [caption, superimpose]
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog(tracks), plane: .caption), caption.id
    )
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog(tracks), plane: .superimpose),
      superimpose.id)
    var settings = CaptionSettings()
    settings.language = .tag(4)
    XCTAssertEqual(settings.language, .tag(4))
    XCTAssertEqual(CaptionSettings().language, .automatic)
  }
  func testB62LanguageTagSelectsItsSubtitleAsset() {
    let japanese = PlaybackTrack(
      id: .fixture(100), kind: .caption, codec: .b62, captionPlane: .caption, captionSubtitleTag: 0)
    let english = PlaybackTrack(
      id: .fixture(101), kind: .caption, codec: .b62, captionPlane: .caption, captionSubtitleTag: 1)
    let tracks = [japanese, english]
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog(tracks), plane: .caption),
      japanese.id)
    var settings = CaptionSettings()
    settings.language = .tag(1)
    XCTAssertEqual(
      settings.selectedComponent(in: selectionCatalog(tracks), plane: .caption), english.id)
    settings.language = .tag(2)
    XCTAssertNil(settings.selectedComponent(in: selectionCatalog(tracks), plane: .caption))
    settings.component = .specified(japanese.id)
    XCTAssertEqual(
      settings.selectedComponent(in: selectionCatalog(tracks), plane: .caption), japanese.id)
  }
  func testExplicitMissingComponentDoesNotFallback() {
    let track = PlaybackTrack(
      id: .fixture(100), kind: .caption, codec: .b24, captionPlane: .caption)
    var settings = CaptionSettings()
    settings.component = .specified(PlaybackTrackID(sourceID: track.id.sourceID, value: 0))
    XCTAssertNil(settings.selectedComponent(in: selectionCatalog([track]), plane: .caption))
    settings.component = .specified(.fixture(999))
    XCTAssertNil(settings.selectedComponent(in: selectionCatalog([track]), plane: .caption))
    settings.component = .specified(track.id)
    XCTAssertNil(settings.selectedComponent(in: selectionCatalog([]), plane: .caption))
  }
  func testAutomaticComponentUsesFirstMatchingPlaneInCatalogOrder() {
    let first = PlaybackTrack(
      id: .fixture(102), kind: .caption, codec: .b24, captionPlane: .caption)
    let second = PlaybackTrack(
      id: .fixture(100), kind: .caption, codec: .b24, captionPlane: .caption)
    let superimpose = PlaybackTrack(
      id: .fixture(101), kind: .caption, codec: .b24, captionPlane: .superimpose)
    let video = PlaybackTrack(
      id: .fixture(103), kind: .video, codec: .mpeg2, captionPlane: .caption)
    let unspecified = PlaybackTrack(id: .fixture(104), kind: .caption, codec: .b24)
    let tracks = [video, unspecified, superimpose, first, second, first]
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog(tracks), plane: .caption), first.id)
    XCTAssertEqual(
      CaptionSettings().selectedComponent(in: selectionCatalog(tracks), plane: .superimpose),
      superimpose.id)
    XCTAssertNil(CaptionSettings().selectedComponent(in: selectionCatalog([]), plane: .caption))
  }
  func testSpecifiedComponentRequiresFullIDKindAndPlane() {
    let id = PlaybackTrackID.fixture(100)
    let foreign = PlaybackTrackID(
      sourceID: PlaybackSourceID(value: id.sourceID.value + 1), value: id.value)
    let matching = PlaybackTrack(id: id, kind: .caption, codec: .b24, captionPlane: .caption)
    let rejected = [
      PlaybackTrack(id: id, kind: .video, codec: .mpeg2, captionPlane: .caption),
      PlaybackTrack(id: id, kind: .caption, codec: .b24),
      PlaybackTrack(id: id, kind: .caption, codec: .b24, captionPlane: .superimpose),
      PlaybackTrack(id: foreign, kind: .caption, codec: .b24, captionPlane: .caption),
    ]
    let settings = CaptionSettings(component: .specified(id))
    XCTAssertNil(settings.selectedComponent(in: selectionCatalog(rejected), plane: .caption))
    XCTAssertEqual(
      settings.selectedComponent(
        in: selectionCatalog(rejected + [matching, matching]), plane: .caption), id)
  }
  func testInvalidTagAndFontSettingsAreRejected() {
    var settings = CaptionSettings()
    settings.language = .tag(8)
    XCTAssertFalse(settings.isValid)
    settings.language = .tag(0)
    settings.fonts.families = [String(repeating: "a", count: 256)]
    XCTAssertFalse(settings.isValid)
  }
}

extension CaptionSelectionTests {
  static func fixtureTimeline(_ file: String = "p5-captions", budget: CaptionBudget? = nil)
    async throws -> (
      CaptionTimeline, PlaybackCatalog
    )
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let worker = MediaWorker()
    worker.configureCaptionBudget(budget)
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/\(file).ts")))),
      purpose: .prepare, service: .automatic, generation: 1)
    let drain = worker.events.consumeSelectionResults()
    defer {
      drain.cancel()
      worker.cancel()
    }
    var timeline: CaptionTimeline?
    var catalog: PlaybackCatalog?
    for await event in worker.events {
      if case .captions(let next, _) = event { timeline = next }
      if case .catalog(let next, _) = event { catalog = next }
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event { break }
      if case .failed(let error, _, _, _) = event { throw error }
    }
    worker.cancel()
    await worker.join()
    return (try XCTUnwrap(timeline), try XCTUnwrap(catalog))
  }
  func testExplicitMissingLanguageStaysPending() async throws {
    let (timeline, catalog) = try await Self.fixtureTimeline()
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog, plane: .caption))
    var settings = CaptionSettings()
    settings.language = .tag(4)
    let document = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption,
        at: PlaybackTime(value: 1500, timescale: 1000),
        settings: settings, revision: 3))
    XCTAssertEqual(document.state, .pending)
    XCTAssertEqual(document.languageTag, 4)
    XCTAssertEqual(timeline.stats.fed, 3)
    let foreign = PlaybackTrackID(
      sourceID: PlaybackSourceID(value: catalog.sourceID.value + 1), value: component.value)
    XCTAssertNil(
      try timeline.select(
        component: foreign, plane: .caption, at: document.start, settings: settings,
        revision: 4))
  }
  func testMissingInitialPCRDoesNotPoisonLaterSuperimposes() async throws {
    let (timeline, catalog) = try await Self.fixtureTimeline("p5-clock-recovery")
    let component = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog, plane: .superimpose))
    let document = try XCTUnwrap(
      timeline.select(
        component: component, plane: .superimpose,
        at: PlaybackTime(value: 3000, timescale: 1000),
        settings: CaptionSettings(), revision: 1))
    XCTAssertEqual(document.state, .available)
    XCTAssertTrue(document.start.valid)
    XCTAssertFalse(document.text.isEmpty)
  }
  func testNoPTSPrivateStreamTwoReachesIndependentSuperimposeStore() async throws {
    let (timeline, catalog) = try await Self.fixtureTimeline("p5-two-planes")
    XCTAssertEqual(timeline.stores.count, 2)
    for plane in [CaptionPlane.caption, .superimpose] {
      let component = try XCTUnwrap(
        CaptionSettings().selectedComponent(in: catalog, plane: plane))
      let doc = try XCTUnwrap(
        timeline.select(
          component: component, plane: plane,
          at: PlaybackTime(value: 3000, timescale: 1000),
          settings: CaptionSettings(), revision: 1))
      XCTAssertEqual(doc.plane, plane)
      XCTAssertEqual(doc.state, .available)
      XCTAssertTrue(doc.start.valid)
      let image = try await doc.render(
        request: {
          var r = KirinoCaptionRenderRequest()
          r.width = 960
          r.height = 540
          return r
        }(), fonts: .init())
      XCTAssertFalse(image.regions.isEmpty)
    }
  }

}

actor CaptionRasterGate {
  var count = 0
  var peak = 0
  private var waiting: [CheckedContinuation<Void, Never>] = []
  func enter() async {
    count += 1
    peak = max(peak, waiting.count + 1)
    await withCheckedContinuation { waiting.append($0) }
  }
  func release() {
    let all = waiting
    waiting.removeAll()
    for waiter in all { waiter.resume() }
  }
}
actor CaptionResultRecorder {
  var results: [CaptionRenderResult] = []
  func append(_ result: CaptionRenderResult) { results.append(result) }
}
extension CaptionSelectionTests {
  func testSeekRejectsOldSelectionAndRender() async throws {
    let (timeline, catalog) = try await Self.fixtureTimeline("p5-two-planes")
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { document, request, fonts in
        await gate.enter()
        return try await document.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let time = PlaybackTime(value: 3000, timescale: 1000, epoch: 1)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: time,
      scope: CaptionScope(generation: 1, revision: 1))
    var deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 2 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 2)
    await coordinator.request(
      timeline: timeline, catalog: catalog, at: time,
      scope: CaptionScope(generation: 2, revision: 2))
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 4 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 4)
    inputAssertEqual(await recorder.results.count, 0)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await recorder.results.count < 2 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let results = await recorder.results
    XCTAssertEqual(results.count, 2)
    XCTAssertTrue(results.allSatisfy { $0.key.scope.generation == 2 })
    inputAssertTrue(await gate.peak <= 2)
  }
}

extension CaptionSelectionTests {
  func testRetainedRasterJobAllowsRealFeedAndPCMSupply() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let worker = MediaWorker()
    let gate = CaptionRasterGate()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { _ in })
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(
          .file(root.appendingPathComponent(".local/fixtures/p5-two-planes.ts")))),
      purpose: .prepare,
      service: .automatic, generation: 1)
    let selections = worker.events.consumeSelectionResults()
    defer {
      selections.cancel()
      worker.cancel()
    }
    var timeline: CaptionTimeline?
    var catalog: PlaybackCatalog?
    var feedAtStall: UInt64?
    var pcmAtStall = 0
    var pcm = 0
    for await event in worker.events {
      if case .captions(let value, _) = event { timeline = value }
      if case .catalog(let value, _) = event { catalog = value }
      if case .media(let media, _) = event {
        if media.kind == .audio { pcm += 1 }
        if feedAtStall == nil, let timeline, let catalog, timeline.stats.fed > 0 {
          await coordinator.request(
            timeline: timeline, catalog: catalog,
            at: PlaybackTime(value: 3000, timescale: 1000),
            scope: CaptionScope(generation: 1, revision: 1))
          let deadline = ContinuousClock.now + .seconds(2)
          while await gate.count < 1 && ContinuousClock.now < deadline {
            await Task.yield()
          }
          feedAtStall = timeline.stats.fed
          pcmAtStall = pcm
        }
      }
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event { break }
      if case .failed(let error, _, _, _) = event {
        await gate.release()
        throw error
      }
    }
    let endFeed = timeline?.stats.fed ?? 0
    worker.cancel()
    await worker.join()
    await gate.release()
    XCTAssertGreaterThan(endFeed, try XCTUnwrap(feedAtStall))
    XCTAssertGreaterThan(pcm, pcmAtStall)
  }
}

extension CaptionSelectionTests {
  static func fixtureProfileTransition() async throws -> (
    (CaptionTimeline, PlaybackCatalog), (CaptionTimeline, PlaybackCatalog)
  ) {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let worker = MediaWorker()
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(
          .file(root.appendingPathComponent(".local/fixtures/p5-oneseg-overlap.ts")))),
      purpose: .prepare, service: .automatic, generation: 1)
    let drain = worker.events.consumeSelectionResults()
    defer {
      drain.cancel()
      worker.cancel()
    }
    var oldTimeline: CaptionTimeline?
    var newTimeline: CaptionTimeline?
    var oldCatalog: PlaybackCatalog?
    var newCatalog: PlaybackCatalog?
    for await event in worker.events {
      if case .captions(let optional, _) = event, let value = optional {
        if value.stores.first?.config.profile == KIRINO_CAPTION_PROFILE_C {
          newTimeline = value
        } else {
          oldTimeline = value
        }
      }
      if case .catalog(let value, _) = event {
        if value.tracks.contains(where: { $0.captionProfile == .profileC }) {
          newCatalog = value
        } else if value.tracks.contains(where: { $0.captionProfile == .profileA }) {
          oldCatalog = value
        }
      }
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event { break }
      if case .failed(let error, _, _, _) = event { throw error }
    }
    worker.cancel()
    await worker.join()
    return (
      (try XCTUnwrap(oldTimeline), try XCTUnwrap(oldCatalog)),
      (try XCTUnwrap(newTimeline), try XCTUnwrap(newCatalog))
    )
  }
}

extension CaptionSelectionTests {
  func testSamePIDProfileChangeRejectsDelayedRaster() async throws {
    let (old, new) = try await Self.fixtureProfileTransition()
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 640, pixelHeight: 360)),
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let time = PlaybackTime(value: 1500, timescale: 1000)
    let scope = CaptionScope(generation: 1, revision: 1)
    await coordinator.request(timeline: old.0, catalog: old.1, at: time, scope: scope)
    var deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 1 && ContinuousClock.now < deadline { await Task.yield() }
    await coordinator.request(timeline: new.0, catalog: new.1, at: time, scope: scope)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 2 && ContinuousClock.now < deadline { await Task.yield() }
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while ContinuousClock.now < deadline {
      let values = await recorder.results.filter { $0.key.plane == .caption && $0.document != nil }
      if values.contains(where: { $0.document?.text == "亜" }) { break }
      await Task.yield()
    }
    let values = await recorder.results.filter { $0.key.plane == .caption && $0.document != nil }
    XCTAssertEqual(values.count, 1)
    XCTAssertEqual(values.first?.document?.text, "亜")
  }
}
