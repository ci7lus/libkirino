import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class InformationTests: XCTestCase, @unchecked Sendable {
  func testMMTTransportCopiesFullIdentifiersAndKeepsB62SeparateFromB24Profile() {
    var package: [UInt8] = [0, 1, 2, 0, 4]
    var asset: [UInt8] = [0, 8, 0, 9]
    let copied = package.withUnsafeBufferPointer { packageBytes in
      asset.withUnsafeBufferPointer { assetBytes in
        var native = KirinoMediaTrackView()
        native.id = KirinoTrackID(source: KirinoSourceID(value: 7), value: 0x1_0000_0001)
        native.codec = KIRINO_CODEC_B62
        native.kind = KIRINO_MEDIA_CAPTION
        native.caption_format = KIRINO_CAPTION_FORMAT_B62
        native.caption_profile = KIRINO_CAPTION_PROFILE_UNKNOWN
        native.transport.kind = KIRINO_TRANSPORT_MMT
        native.transport.value.mmt = KirinoMMTTrackView(
          context_id: 42,
          package_id: KirinoBytesView(data: packageBytes.baseAddress, size: packageBytes.count),
          asset_id: KirinoBytesView(data: assetBytes.baseAddress, size: assetBytes.count),
          packet_id: 0xf300)
        return PlaybackTrack(native)
      }
    }
    package = [255]
    asset = [255]
    guard case .mmt(let transport) = copied.transport else {
      return XCTFail("MMT transport missing")
    }
    XCTAssertEqual(transport.packageID, [0, 1, 2, 0, 4])
    XCTAssertEqual(transport.assetID, [0, 8, 0, 9])
    XCTAssertEqual(transport.contextID, 42)
    XCTAssertEqual(transport.packetID, 0xf300)
    XCTAssertNil(copied.transport.tsInformation)
    XCTAssertEqual(copied.captionFormat, .b62)
    XCTAssertEqual(copied.captionProfile, .unknown)
    XCTAssertEqual(copied.codec, .b62)
    XCTAssertEqual(copied.id.sourceID.value, 7)
    XCTAssertEqual(copied.id.value, 0x1_0000_0001)
  }

  @OutputActor func testReceivedInformationHasItsOwnAcquisitionEpoch() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let catalog = try await session.prepare(.file(URL(fileURLWithPath: "/unused.ts")))
    var q = KirinoAcquisitionSummary()
    q.observation = KirinoObservationID(
      source: KirinoSourceID(value: catalog.sourceID.value),
      acquisition_epoch: catalog.observation.acquisitionEpoch + 1)
    var format = KirinoInputInfo()
    format.source = q.observation.source
    format.outer = KIRINO_OUTER_TS188
    format.inner = KIRINO_INNER_TS
    format.state = KIRINO_INPUT_IDENTIFIED
    worker.information?.publish(
      NativeInformationPublication(
        generation: await session.generation, summary: q,
        format: InputFormatInformation(format), time: RecordingTimeInformation(.init()),
        si: nil, clock: nil))
    let input = await session.inputInformation()
    XCTAssertEqual(input.state, .available)
    XCTAssertEqual(input.format?.inner, .ts)
    XCTAssertEqual(
      input.stamp.observation?.acquisitionEpoch, catalog.observation.acquisitionEpoch + 1)
    let tracks = await session.trackInformation()
    XCTAssertEqual(tracks.observation, catalog.observation)
    let si = await session.serviceInformation()
    XCTAssertEqual(si.stamp.observation, input.stamp.observation)
    await session.stop()
  }
  func testInitialInformationPrecedesCatalogAcknowledgement() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let prepared = try PreparedSource(
      .file(root.appendingPathComponent(".local/fixtures/p3-audio-only.ts")))
    let worker = MediaWorker()
    worker.start(
      source: prepared, purpose: .prepare, serviceID: nil, generation: 17, seek: nil)
    var events = worker.events.makeAsyncIterator()
    let event = await events.next()
    let information = worker.information?.latest()
    worker.cancel()
    await worker.join()
    guard case .catalog(let catalog, _) = event else {
      return XCTFail("worker did not prepare the catalog")
    }
    XCTAssertNotNil(information)
    XCTAssertEqual(information?.format.inner, .ts)
    XCTAssertEqual(information?.stamp.observation, catalog.observation)
  }
  private func analysis() throws -> OpaquePointer {
    var c = KirinoAnalysisConfig()
    c.mode = KIRINO_ANALYSIS_CONTINUOUS
    var a: OpaquePointer?
    inputAssertEqual(kirino_analysis_create(&c, &a), KIRINO_OK)
    return try XCTUnwrap(a)
  }
  private func publication(_ a: OpaquePointer, generation: UInt64 = 1) throws
    -> NativeInformationPublication
  {
    var q = KirinoAcquisitionSummary()
    inputAssertEqual(kirino_analysis_query(a, &q), KIRINO_OK)
    var si: OpaquePointer?
    inputAssertEqual(kirino_analysis_snapshot(a, 0, &si), KIRINO_OK)
    return NativeInformationPublication(
      generation: generation, summary: q, format: InputFormatInformation(.init()),
      time: RecordingTimeInformation(.init()),
      si: NativeSIInformation(adopting: try XCTUnwrap(si)), clock: nil)
  }
  func testEveryLanguageFragmentGenreAndRawDescriptorSurvivesProducer() async throws {
    let a = try analysis()
    var f = InformationFixture()
    f.headers()
    f.events()
    inputAssertEqual(f.feed(a, offset: 0), KIRINO_OK)
    let p = try publication(a)
    kirino_analysis_destroy(a)
    let executor = InformationExecutor()
    let v = await executor.services(p)
    inputAssertEqual(v.programs.count, 1)
    let event = try XCTUnwrap(v.programs.first)
    inputAssertEqual(event.shortEvents.map(\.language), ["eng", "jpn"])
    inputAssertEqual(event.shortEvents.map { $0.name.utf8 }, ["Ｅ", "Ｊ"])
    inputAssertEqual(event.extendedFragments.map(\.number), [1, 0])
    inputAssertEqual(event.extendedGroups.first?.items.count, 2)
    XCTAssertFalse(event.extendedGroups.first?.complete ?? true)
    inputAssertEqual(event.genres.count, 2)
    inputAssertEqual(event.descriptors.last?.raw, Data([1, 2, 3]))
    XCTAssertFalse(event.descriptorsComplete)
    inputAssertEqual(v.services.first?.name.utf8, "ＡＢ")
    let again = await executor.services(p)
    XCTAssertTrue(v === again)
    inputAssertEqual(await executor.conversions, 1)
  }
  func testProjectedProgramPreservesCurrentAcquisitionAndEveryLanguage() throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var f = InformationFixture()
    f.headers()
    f.events()
    inputAssertEqual(f.feed(a, offset: 0), KIRINO_OK)
    let p = try publication(a)
    let si = try XCTUnwrap(p.si?.handle)
    let native = try XCTUnwrap(kirino_si_snapshot_view(si)).pointee
    var value = KirinoProgramProjectionView()
    value.state = KIRINO_PROJECTION_KNOWN
    value.acquisition = KirinoAcquisitionItem(
      state: KIRINO_ACQUISITION_PARTIAL, reasons: UInt32(KIRINO_ACQUISITION_REASON_INCOMPLETE)
    )
    value.present = native.events
    let identity = PresentationIdentity(
      scope: PresentationScope(
        sourceID: try XCTUnwrap(p.stamp.observation?.source), generation: 1, epoch: 55),
      nativeEpoch: 1, sampleID: nil, trackID: .fixture(100),
      pts: PlaybackTime(value: 0, timescale: 1, epoch: 55),
      duration: PlaybackTime(value: 1, timescale: 25, epoch: 55))
    let result = SIValueProjector.projection(value, si: si, identity: identity, stamp: p.stamp)
      .0
    inputAssertEqual(result.state, .known)
    inputAssertEqual(result.programAcquisition, .partial)
    inputAssertEqual(
      result.programAcquisitionReasons, UInt32(KIRINO_ACQUISITION_REASON_INCOMPLETE))
    inputAssertEqual(result.present?.shortEvents.map(\.language), ["eng", "jpn"])
  }
  func testDuplicateAndStateOnlyReceiptReuseContentAndCompleteEmptyMeansAbsent() async throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var f = InformationFixture()
    f.headers()
    f.events()
    inputAssertEqual(f.feed(a, offset: 0), KIRINO_OK)
    var offset = UInt64(f.data.count)
    let executor = InformationExecutor()
    let first = await executor.services(try publication(a))
    var repeated = InformationFixture()
    repeated.continuity = f.continuity
    repeated.events()
    inputAssertEqual(repeated.feed(a, offset: offset), KIRINO_OK)
    offset += UInt64(repeated.data.count)
    let unchanged = await executor.services(try publication(a))
    XCTAssertTrue(first === unchanged)
    var partial = InformationFixture()
    partial.continuity = repeated.continuity
    partial.events(version: 1, empty: true, firstOnly: true)
    inputAssertEqual(partial.feed(a, offset: offset), KIRINO_OK)
    offset += UInt64(partial.data.count)
    let acquiring = await executor.services(try publication(a))
    inputAssertEqual(acquiring.programs.count, 1)
    inputAssertEqual(acquiring.programState, .partial)
    inputAssertEqual(await executor.conversions, 1)
    var empty = InformationFixture()
    empty.continuity = partial.continuity
    empty.events(version: 1, empty: true)
    inputAssertEqual(empty.feed(a, offset: offset), KIRINO_OK)
    let absent = await executor.services(try publication(a))
    inputAssertEqual(absent.programState, .absent)
    XCTAssertTrue(absent.programs.isEmpty)
    inputAssertEqual(first.programs.count, 1)
  }
  func testBroadcastClockTicksDoNotReconvertUnchangedServiceContent() async throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var initial = InformationFixture()
    initial.headers()
    initial.events()
    inputAssertEqual(initial.feed(a, offset: 0), KIRINO_OK)
    var offset = UInt64(initial.data.count)
    var continuity = initial.continuity
    let executor = InformationExecutor()
    _ = await executor.services(try publication(a))
    var previous: ServiceInformationSnapshot?
    for second in [UInt8(1), 2] {
      var tick = InformationFixture()
      tick.continuity = continuity
      tick.add(0x14, [0x70, 0x70, 5, 0x9e, 0x8b, 9, 0, second])
      inputAssertEqual(tick.feed(a, offset: offset), KIRINO_OK)
      offset += UInt64(tick.data.count)
      continuity = tick.continuity
      let value = await executor.services(try publication(a))
      inputAssertEqual(await executor.conversions, 1)
      if let previous { XCTAssertTrue(value === previous) }
      previous = value
    }
  }
  func testRetainedCopyBudgetRejectsNewConversionWithoutBreakingOldValue() async throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var f = InformationFixture()
    f.headers()
    f.events()
    inputAssertEqual(f.feed(a, offset: 0), KIRINO_OK)
    let p = try publication(a)
    let first = await InformationExecutor().services(p)
    let si = try XCTUnwrap(p.si?.handle)
    var held: [OpaquePointer] = []
    defer {
      for item in held { kirino_information_bytes_release(item) }
    }
    while true {
      var lease: OpaquePointer?
      if kirino_si_reserve_copied_bytes(si, 1024, &lease) != KIRINO_OK { break }
      held.append(try XCTUnwrap(lease))
    }
    let executor = InformationExecutor()
    let limited = await executor.services(p)
    inputAssertEqual(limited.state, .limited)
    inputAssertEqual(first.programs.first?.shortEvents.first?.language, "eng")
    for item in held { kirino_information_bytes_release(item) }
    held.removeAll()
    let recovered = await executor.services(p)
    inputAssertEqual(recovered.programs.first?.shortEvents.first?.language, "eng")
  }
  @OutputActor func testNativeSnapshotRetriesAfterRetainedQuotaReturns() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let bytes = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p3-audio-only.ts"))
    var fixture = InformationFixture()
    fixture.events()
    let body = bytes + fixture.data + bytes.suffix(188 * 20)
    let server = try HTTPFixtureServer(
      .persistentDelayed, body: body, initialBytes: bytes.count)
    defer { server.stop() }
    let worker = MediaWorker()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(.http(HTTPRequest(url: server.url, kind: .live)))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while worker.waitingReaders == 0 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(worker.waitingReaders, 1)
    let initial = try XCTUnwrap(worker.information?.latest())
    let si = try XCTUnwrap(initial.si?.handle)
    let clock = try XCTUnwrap(initial.clock?.handle)
    let service = try XCTUnwrap(kirino_si_snapshot_view(si)?.pointee.services).pointee.id
    var leases: [OpaquePointer] = []
    defer {
      for lease in leases { kirino_program_projection_release(lease) }
    }
    while true {
      var p: OpaquePointer?
      guard kirino_program_project_publication(si, clock, service, .init(), &p) == KIRINO_OK
      else {
        break
      }
      leases.append(try XCTUnwrap(p))
    }
    XCTAssertGreaterThan(leases.count, 0)
    server.releaseDelayedBodies()
    try await Task.sleep(for: .milliseconds(200))
    try await session.selectAudio(.automatic)
    let failed = ContinuousClock.now + .seconds(3)
    while ContinuousClock.now < failed {
      if let p = worker.information?.latest(),
        p.summary.state_revision != initial.summary.state_revision,
        p.si == nil
      {
        break
      }
      await Task.yield()
    }
    let refused = try XCTUnwrap(worker.information?.latest())
    XCTAssertNil(refused.si)
    XCTAssertNil(refused.clock)
    for lease in leases { kirino_program_projection_release(lease) }
    leases.removeAll()
    worker.requestInformationRetry()
    let recovery = ContinuousClock.now + .seconds(3)
    while (worker.information?.latest()?.si == nil
      || worker.information?.latest()?.clock == nil)
      && ContinuousClock.now < recovery
    {
      try await Task.sleep(for: .milliseconds(10))
    }
    let recovered = try XCTUnwrap(worker.information?.latest())
    XCTAssertNotNil(recovered.si)
    XCTAssertNotNil(recovered.clock)
    XCTAssertEqual(
      recovered.summary.typed_content_revision, refused.summary.typed_content_revision)
    XCTAssertEqual(
      recovered.summary.clock_mapping_revision, refused.summary.clock_mapping_revision)
    await session.stop()
  }

  @OutputActor func testOptionalSIExhaustionAndUnconsumedUpdatesDoNotStopPCMOrControl()
    async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let bytes = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p3-audio-only.ts"))
    let server = try HTTPFixtureServer(
      .persistentDelayed, body: bytes, initialBytes: bytes.count * 3 / 4 + 1)
    defer { server.stop() }
    let worker = MediaWorker()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    var streams: [InformationObservation] = []
    for _ in 0..<8 { streams.append(try await session.observeInformation([.acquisitionDetails])) }
    _ = try await session.prepare(.http(HTTPRequest(url: server.url, kind: .live)))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(3)
    while worker.waitingReaders == 0 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(worker.waitingReaders, 1)
    let p = try XCTUnwrap(worker.information?.latest())
    let si = try XCTUnwrap(p.si?.handle)
    var leases: [OpaquePointer] = []
    defer {
      for lease in leases { kirino_information_bytes_release(lease) }
    }
    for size in [65536, 1024] {
      while true {
        var raw: OpaquePointer?
        if kirino_si_reserve_copied_bytes(si, size, &raw) != KIRINO_OK { break }
        leases.append(try XCTUnwrap(raw))
      }
    }
    let limited = await session.serviceInformation()
    inputAssertEqual(limited.state, .limited)
    let before = backend.audioPTS.count
    server.releaseDelayedBodies()
    let progress = ContinuousClock.now + .seconds(3)
    while backend.audioPTS.count <= before && ContinuousClock.now < progress {
      backend.currentTime = CMTimeAdd(backend.currentTime, CMTime(value: 1, timescale: 20))
      await Task.yield()
    }
    XCTAssertGreaterThan(backend.audioPTS.count, before)
    await session.pause()
    inputAssertEqual(await session.activeWorkers, 0)
    await session.stop()
    inputAssertEqual(await session.state, .idle)
    withExtendedLifetime(streams) {}
  }

  func testIndependentRunnerUsesTheSameOwnedSIModels() async throws {
    var f = InformationFixture()
    f.headers()
    f.events()
    let file = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    try f.data.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    let result = try await AnalysisRunner.run(
      source: .file(file), request: .init(information: [.services, .events]))
    let value = await result.serviceInformation()
    let again = await result.serviceInformation()
    XCTAssertTrue(value === again)
    inputAssertEqual(value.programs.first?.shortEvents.map(\.language), ["eng", "jpn"])
  }

  func testIndependentClockRequestExposesOwnedIntervalsAnchorsAndPoints() async throws {
    var f = InformationFixture()
    f.headers()
    f.events()
    f.timing()
    let file = FileManager.default.temporaryDirectory.appendingPathComponent(
      UUID().uuidString + ".ts")
    try f.data.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    let result = try await AnalysisRunner.run(
      source: .file(file), request: .init(information: [.clockMapping, .broadcastTime]))
    inputAssertEqual(result.termination, .satisfied)
    let clock = await result.clockInformation()
    let again = await result.clockInformation()
    XCTAssertTrue(clock === again)
    inputAssertEqual(clock.state, .available)
    inputAssertEqual(clock.observation, result.observation)
    inputAssertEqual(clock.points.count, 1)
    inputAssertEqual(clock.intervals.count, 1)
    inputAssertEqual(clock.anchors.count, 1)
    inputAssertEqual(clock.points.first?.state, .known)
    inputAssertEqual(result.broadcastTime?.value, 1)
    XCTAssertTrue(clock.originObserved)
    XCTAssertNil(clock.recordingStart.estimatedDate)
  }
  @OutputActor func testAudioReceiptUsesCoveredRendererPositionAndRejectsUncoveredClock()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let sample = try SyntheticSamples.audio(frames: 4800)
    let media = OwnedMedia(
      sample: sample, kind: .audio, trackID: .fixture(100), nativeEpoch: 1, formatID: 1,
      bytes: 38400)
    let worker = FakeMediaWorker(kinds: [.audio], firstMedia: media)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/unused.ts")))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while await session.deliveredAudioSamples == 0 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    backend.currentTime = CMTime(value: 50, timescale: 1000)
    let receipt = await session.presentationInformation()
    inputAssertEqual(receipt.identity?.pts.value, 0)
    inputAssertEqual(receipt.position?.value, 50)
    inputAssertEqual(receipt.position?.timescale, 1000)
    backend.currentTime = CMTime(value: 150, timescale: 1000)
    let uncovered = await session.presentationInformation()
    XCTAssertNil(uncovered.identity)
    await session.stop()
  }
  @OutputActor func testNativeInformationPublishesUpdatesWithoutGetterPolling() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let catalog = try await session.prepare(.file(URL(fileURLWithPath: "/unused.ts")))
    let updates = try await session.observeInformation([.acquisitionDetails])
    let observed = Task {
      for try await u in updates {
        if u.values.contains(where: {
          if case .acquisitionDetails(let v) = $0 { return v.services.state == .available }
          return false
        }) {
          return true
        }
      }
      return false
    }
    var q = KirinoAcquisitionSummary()
    q.observation = KirinoObservationID(
      source: KirinoSourceID(value: catalog.sourceID.value),
      acquisition_epoch: catalog.observation.acquisitionEpoch + 1)
    q.services.state = KIRINO_ACQUISITION_AVAILABLE
    q.state_revision = 100
    let generation = await session.generation
    worker.information?.publish(
      NativeInformationPublication(
        generation: generation, summary: q, format: InputFormatInformation(.init()),
        time: RecordingTimeInformation(.init()), si: nil, clock: nil))
    try await Task.sleep(for: .milliseconds(200))
    observed.cancel()
    inputAssertTrue(try await observed.value)
    await session.stop()
  }
  @OutputActor func testTrackRevisionIncludesAppliedAvailabilityAtUnchangedRequestRevision()
    async throws
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let catalog = try await session.prepare(.file(URL(fileURLWithPath: "/unused.ts")))
    let before = await session.trackInformation()
    let generation = await session.generation
    _ = await session.receive(
      .audioSelection(
        TrackSelectionResult(
          sourceID: catalog.sourceID,
          requestRevision: before.audioSelection.requestedRevision,
          appliedRevision: before.audioSelection.appliedRevision, outputRevision: 2,
          appliedTrack: nil, availability: .unavailable, reason: .alignmentLimit),
        generation: generation))
    let after = await session.trackInformation()
    XCTAssertGreaterThan(after.revision, before.revision)
    inputAssertEqual(after.audioSelection.availability, .unavailable)
    inputAssertEqual(
      after.audioSelection.requestedRevision, before.audioSelection.requestedRevision)
    await session.stop()
  }
  @OutputActor func testOldGenerationAndSourceCannotBecomeCurrentAtEqualRevisions() async throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var f = InformationFixture()
    f.headers()
    f.events()
    inputAssertEqual(f.feed(a, offset: 0), KIRINO_OK)
    let original = try publication(a)
    let first = FakeMediaWorker()
    let second = FakeMediaWorker()
    let workers = InformationWorkers([first, second])
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { workers.next() })
    let firstCatalog = try await session.prepare(.file(URL(fileURLWithPath: "/unused-one.ts")))
    let generation = await session.generation
    var q = original.summary
    q.observation = KirinoObservationID(
      source: KirinoSourceID(value: firstCatalog.sourceID.value),
      acquisition_epoch: firstCatalog.observation.acquisitionEpoch)
    var format = KirinoInputInfo()
    format.source = q.observation.source
    format.outer = KIRINO_OUTER_TS188
    format.inner = KIRINO_INNER_TS
    format.state = KIRINO_INPUT_IDENTIFIED
    let old = NativeInformationPublication(
      generation: generation, summary: q, format: InputFormatInformation(format),
      time: original.time, si: original.si, clock: nil)
    first.information?.publish(old)
    inputAssertEqual(await session.inputInformation().format?.outer, .ts188)
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/unused-two.ts")))
    second.information?.publish(old)
    let rejected = await session.inputInformation()
    XCTAssertNil(rejected.format)
    let newGeneration = await session.generation
    second.information?.publish(
      NativeInformationPublication(
        generation: newGeneration, summary: q, format: old.format, time: old.time,
        si: old.si, clock: nil))
    let foreign = await session.inputInformation()
    XCTAssertNil(foreign.format)
    inputAssertEqual(await session.serviceInformation().state, .unobserved)
    await session.stop()
  }

}

private final class InformationWorkers: @unchecked Sendable {
  let lock = NSLock()
  var workers: [FakeMediaWorker]
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  func next() -> FakeMediaWorker { lock.withLock { workers.removeFirst() } }
}
