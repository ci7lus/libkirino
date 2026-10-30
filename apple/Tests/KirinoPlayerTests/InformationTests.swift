import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class InformationTests: XCTestCase, @unchecked Sendable {
  func testOrdinaryMMTContextOwnsAddressesAndRetainsCopyReservation() throws {
    for version: UInt8 in [4, 6] {
      let a = try analysis()
      defer { kirino_analysis_destroy(a) }
      let publication = try publication(a)
      let si = try XCTUnwrap(publication.si?.handle)
      let before = kirino_si_available_copied_bytes(si)
      var native = KirinoMMTContextView()
      native.kind = KIRINO_MMT_CONTEXT_ORDINARY_UDP
      native.value.ordinary_udp.ip_version = version
      native.value.ordinary_udp.source_port = 1234
      native.value.ordinary_udp.destination_port = 5678
      withUnsafeMutableBytes(of: &native.value.ordinary_udp.source) {
        $0.initializeMemory(as: UInt8.self, repeating: 1)
      }
      withUnsafeMutableBytes(of: &native.value.ordinary_udp.destination) {
        $0.initializeMemory(as: UInt8.self, repeating: 2)
      }
      var plan = InformationCopyPlan()
      let initialBytes = plan.bytes
      plan.context(native)
      XCTAssertGreaterThan(plan.bytes, initialBytes + 256)
      var storage: InformationStorage? = try XCTUnwrap(
        InformationStorage(si: si, bytes: plan.bytes))
      var context: MMTContext? = MMTContext(native, storage: storage)
      XCTAssertEqual(context, MMTContext(native))
      var address: Data? = {
        guard case .ordinaryUDP(let flow) = context else { return nil }
        XCTAssertEqual(flow.ipVersion, version)
        XCTAssertEqual(flow.sourcePort, 1234)
        XCTAssertEqual(flow.destinationPort, 5678)
        return flow.sourceAddress
      }()
      withUnsafeMutableBytes(of: &native.value.ordinary_udp.source) {
        $0.initializeMemory(as: UInt8.self, repeating: 9)
      }
      XCTAssertNotEqual(context, MMTContext(native))
      context = nil
      storage = nil
      XCTAssertEqual(address, Data(repeating: 1, count: version == 4 ? 4 : 16))
      XCTAssertLessThan(kirino_si_available_copied_bytes(si), before)
      address = nil
      XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
    }
  }

  func testClockAndServiceKeyBytesRetainTheirActualCopyLeaseAfterParentDies() throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    let publication = try publication(a)
    let si = try XCTUnwrap(publication.si?.handle)
    let before = kirino_si_available_copied_bytes(si)
    for sourcePoint in [false, true] {
      var bytes: [UInt8] = [0, 1, 0, 101]
      var retained: Data?
      try bytes.withUnsafeMutableBufferPointer { buffer in
        var native = KirinoClockPointView()
        native.kind = KIRINO_TRANSPORT_MMT
        native.value.mmt.track.kind = KIRINO_TRANSPORT_MMT
        native.value.mmt.track.value.mmt.package_id = .init(
          data: buffer.baseAddress, size: buffer.count)
        native.value.mmt.track.value.mmt.asset_id = .init(
          data: buffer.baseAddress, size: buffer.count)
        var service = KirinoServiceTransportView()
        service.kind = KIRINO_TRANSPORT_MMT
        service.value.mmt.package_id = .init(data: buffer.baseAddress, size: buffer.count)
        var plan = InformationCopyPlan()
        if sourcePoint { plan.clock(native) } else { plan.transport(service) }
        var storage: InformationStorage? = try XCTUnwrap(
          InformationStorage(si: si, bytes: plan.bytes))
        if sourcePoint {
          var point: ObservedClockPoint? = ObservedClockPoint(native, storage: storage)
          guard case .mmt(let source) = point?.detail, case .mmt(let track) = source.track else {
            return XCTFail("Missing MMT clock source")
          }
          retained = track.assetID
          point = nil
        } else {
          var transport: ServiceTransport? = ServiceTransport(service, storage: storage)
          guard case .mmt(let value) = transport else { return XCTFail("Missing MMT service") }
          retained = value.packageID
          transport = nil
        }
        storage = nil
        buffer.initialize(repeating: 9)
      }
      XCTAssertEqual(retained, Data([0, 1, 0, 101]))
      XCTAssertLessThan(kirino_si_available_copied_bytes(si), before)
      retained = nil
      XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
    }
  }

  private func tsDetails(
    _ value: BroadcastProgram?, file: StaticString = #filePath,
    line: UInt = #line
  ) throws -> BroadcastTSProgramDetails {
    let program = try XCTUnwrap(value, file: file, line: line)
    guard case .ts(let details) = program.details else {
      XCTFail("Expected TS event details", file: file, line: line)
      throw PlaybackFailure.invalidValue
    }
    return details
  }
  private func mmtEventValue(
    title: KirinoSITextView, description: KirinoSITextView,
    storage: InformationStorage
  ) -> BroadcastProgram {
    var native = KirinoSIEventView()
    native.subject.kind = KIRINO_TRANSPORT_MMT
    native.subject.actual = true
    native.subject.value.mmt.context.kind = KIRINO_MMT_CONTEXT_HCFB
    native.subject.value.mmt.context.value.hcfb_cid = 42
    native.subject.value.mmt.original_network_id = 1234
    native.subject.value.mmt.tlv_stream_id = 65000
    native.subject.value.mmt.service_id = 7
    native.source.kind = KIRINO_TRANSPORT_MMT
    native.source.table_id = 0x8b
    native.source.value.mmt.context.kind = KIRINO_MMT_CONTEXT_HCFB
    native.source.value.mmt.context.value.hcfb_cid = 42
    native.source.value.mmt.packet_id = 0x8001
    native.event_id = 9
    native.version = 2
    native.observed_offset = 777
    native.details.mmt.title = title
    native.details.mmt.description = description
    native.details.mmt.extended_description = description
    native.details.mmt.raw_descriptors.state = KIRINO_ACQUISITION_UNSUPPORTED
    native.details.mmt.fragment_structure.state = KIRINO_ACQUISITION_UNSUPPORTED
    let language: [UInt8] = [106, 112, 110]
    return language.withUnsafeBufferPointer { language in
      native.details.mmt.language = .init(data: language.baseAddress, size: language.count)
      let items = [KirinoSIMMTExtendedItemView(description: title, value: description)]
      return items.withUnsafeBufferPointer { items in
        native.details.mmt.extended_items = items.baseAddress
        native.details.mmt.extended_item_count = items.count
        return BroadcastProgram(native, storage)
      }
    }
  }
  func testObservedEmptyARIBTextValueDiffersFromUnobserved() throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    let p = try publication(a)
    let si = try XCTUnwrap(p.si?.handle)
    let storage = try XCTUnwrap(InformationStorage(si: si, bytes: 4096))
    var native = KirinoSITextView()
    native.encoding = KIRINO_SI_TEXT_ARIB
    native.complete = true
    let empty = BroadcastText(native, storage)
    native.complete = false
    let unobserved = BroadcastText(native, storage)
    XCTAssertEqual(empty.utf8, "")
    XCTAssertNil(unobserved.utf8)
    XCTAssertNotEqual(empty, unobserved)
  }
  func testMMTEventValueCopiesUTF8AndExtractedDetailsRetainCopyQuota() throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    let p = try publication(a)
    let si = try XCTUnwrap(p.si?.handle)
    let before = kirino_si_available_copied_bytes(si)
    var storage: InformationStorage? = try XCTUnwrap(InformationStorage(si: si, bytes: 65536))
    var raw: [UInt8] = [65, 0, 0xf0, 0x9f, 0x98, 0x80]
    var program: BroadcastProgram? = raw.withUnsafeBufferPointer { raw in
      let pointer = UnsafeRawPointer(raw.baseAddress!).assumingMemoryBound(to: CChar.self)
      let title = KirinoSITextView(
        raw: raw.baseAddress, raw_size: raw.count,
        utf8: pointer, utf8_size: raw.count, complete: true, invalid_count: 0,
        encoding: KIRINO_SI_TEXT_UTF8)
      let empty = KirinoSITextView(
        raw: raw.baseAddress, raw_size: 0,
        utf8: pointer, utf8_size: 0, complete: true, invalid_count: 0,
        encoding: KIRINO_SI_TEXT_UTF8)
      return mmtEventValue(title: title, description: empty, storage: storage!)
    }
    raw[0] = 255
    XCTAssertEqual(
      program?.subject,
      .mmt(
        .init(
          context: .hcfb(cid: 42), originalNetworkID: 1234,
          tlvStreamID: 65000, serviceID: 7)))
    XCTAssertEqual(program?.source, .mmt(context: .hcfb(cid: 42), packetID: 0x8001))
    XCTAssertEqual(program?.association, .unresolved)
    var held: BroadcastMMTProgramDetails? = {
      if case .mmt(let details)? = program?.details { return details }
      return nil
    }()
    XCTAssertNotNil(held)
    storage = nil
    program = nil
    XCTAssertEqual(held?.title.utf8, "A\0😀")
    XCTAssertEqual(held?.title.raw, Data([65, 0, 0xf0, 0x9f, 0x98, 0x80]))
    XCTAssertEqual(held?.title.encoding, .utf8)
    XCTAssertEqual(held?.language, [106, 112, 110])
    XCTAssertEqual(held?.description.utf8, "")
    XCTAssertEqual(held?.extendedItems.first?.description.utf8, "A\0😀")
    XCTAssertEqual(held?.rawDescriptors.state, .unsupported)
    XCTAssertEqual(held?.fragmentStructure.state, .unsupported)
    XCTAssertLessThan(kirino_si_available_copied_bytes(si), before)
    held = nil
    XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
  }
  func testMMTEventValuePreservesInvalidRawWithoutInventingValidUTF8() throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    let p = try publication(a)
    let si = try XCTUnwrap(p.si?.handle)
    let storage = try XCTUnwrap(InformationStorage(si: si, bytes: 65536))
    var raw: [UInt8] = [0xf0, 0x28, 0x8c, 0x28]
    let program = raw.withUnsafeBufferPointer { raw in
      let title = KirinoSITextView(
        raw: raw.baseAddress, raw_size: raw.count,
        utf8: nil, utf8_size: 0, complete: false, invalid_count: 2,
        encoding: KIRINO_SI_TEXT_UTF8)
      var missing = KirinoSITextView()
      missing.encoding = KIRINO_SI_TEXT_UTF8
      return mmtEventValue(title: title, description: missing, storage: storage)
    }
    raw = [0]
    guard case .mmt(let details) = program.details else { return XCTFail("MMT details missing") }
    XCTAssertEqual(details.title.raw, Data([0xf0, 0x28, 0x8c, 0x28]))
    XCTAssertNil(details.title.utf8)
    XCTAssertFalse(details.title.complete)
    XCTAssertEqual(details.title.invalidCount, 2)
    XCTAssertEqual(details.title.encoding, .utf8)
    XCTAssertNil(details.description.utf8)
    XCTAssertEqual(details.extendedItems.first?.description.raw, details.title.raw)
  }
  func testMMTTransportCopiesFullIdentifiersAndKeepsB62SeparateFromB24Profile() {
    var package: [UInt8] = [0, 1, 2, 0, 4]
    var asset: [UInt8] = [0, 8, 0, 9]
    let copied = package.withUnsafeBufferPointer { packageBytes in
      asset.withUnsafeBufferPointer { assetBytes in
        var native = KirinoMediaTrackView()
        native.id = KirinoTrackID(source: KirinoSourceID(value: 7), value: 0x1_0000_0001)
        native.codec = KIRINO_CODEC_B62
        native.kind = KIRINO_MEDIA_CAPTION
        native.has_component_tag = true
        native.component_tag = 0x1230
        native.caption_format = KIRINO_CAPTION_FORMAT_B62
        native.caption_profile = KIRINO_CAPTION_PROFILE_UNKNOWN
        native.transport.kind = KIRINO_TRANSPORT_MMT
        var context = KirinoMMTContextView()
        context.kind = KIRINO_MMT_CONTEXT_HCFB
        context.value.hcfb_cid = 42
        native.transport.value.mmt = KirinoMMTTrackView(
          context: context,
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
    XCTAssertEqual(transport.packageID, Data([0, 1, 2, 0, 4]))
    XCTAssertEqual(transport.assetID, Data([0, 8, 0, 9]))
    XCTAssertEqual(transport.context, .hcfb(cid: 42))
    XCTAssertEqual(transport.packetID, 0xf300)
    XCTAssertNil(copied.transport.tsInformation)
    XCTAssertEqual(copied.captionFormat, .b62)
    XCTAssertEqual(copied.captionProfile, .unknown)
    XCTAssertEqual(copied.codec, .b62)
    XCTAssertEqual(copied.componentTag, 0x1230)
    XCTAssertEqual(copied.id.sourceID.value, 7)
    XCTAssertEqual(copied.id.value, 0x1_0000_0001)
  }

  @OutputActor func testReceivedInformationHasItsOwnAcquisitionEpoch() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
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
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p3-audio-only.ts"))))
    let worker = MediaWorker()
    worker.start(
      source: prepared, purpose: .prepare, service: .automatic, generation: 17, seek: nil)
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
  func testMissingSIIsNotReplacedByPreviouslyCachedAvailableValue() async throws {
    let a = try analysis()
    defer { kirino_analysis_destroy(a) }
    var wire = InformationFixture()
    wire.headers()
    wire.events()
    XCTAssertEqual(wire.feed(a, offset: 0), KIRINO_OK)
    let actual = try publication(a)
    let executor = InformationExecutor()
    let acquired = await executor.services(actual)
    XCTAssertEqual(acquired.programState, .available)
    let missing = NativeInformationPublication(
      generation: actual.generation,
      summary: actual.summary, format: actual.format, time: actual.time, si: nil, clock: nil)
    let first = await executor.services(missing)
    let repeated = await executor.services(missing)
    XCTAssertEqual(first.programState, .limited)
    XCTAssertEqual(repeated.programState, .limited)
    XCTAssertTrue(repeated.programs.isEmpty)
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
    inputAssertEqual(try tsDetails(event).shortEvents.map(\.language), ["eng", "jpn"])
    inputAssertEqual(try tsDetails(event).shortEvents.map { $0.name.utf8 }, ["Ｅ", "Ｊ"])
    inputAssertEqual(try tsDetails(event).extendedFragments.map(\.number), [1, 0])
    inputAssertEqual(try tsDetails(event).extendedGroups.first?.items.count, 2)
    XCTAssertFalse(try tsDetails(event).extendedGroups.first?.complete ?? true)
    inputAssertEqual(event.genres.count, 2)
    inputAssertEqual(try tsDetails(event).descriptors.last?.raw, Data([1, 2, 3]))
    XCTAssertFalse(try tsDetails(event).descriptorsComplete)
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
    inputAssertEqual(try tsDetails(result.present).shortEvents.map(\.language), ["eng", "jpn"])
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
    inputAssertEqual(try tsDetails(first.programs.first).shortEvents.first?.language, "eng")
    for item in held { kirino_information_bytes_release(item) }
    held.removeAll()
    let recovered = await executor.services(p)
    inputAssertEqual(try tsDetails(recovered.programs.first).shortEvents.first?.language, "eng")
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
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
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
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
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
      source: PlaybackSourceContext(.file(file)), request: .init(information: [.services, .events]))
    let value = await result.serviceInformation()
    let again = await result.serviceInformation()
    XCTAssertTrue(value === again)
    inputAssertEqual(
      try tsDetails(value.programs.first).shortEvents.map(\.language), ["eng", "jpn"])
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
      source: PlaybackSourceContext(.file(file)),
      request: .init(information: [.clockMapping, .broadcastTime]))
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
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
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
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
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
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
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
    let firstCatalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused-one.ts"))))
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
    _ = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused-two.ts"))))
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
