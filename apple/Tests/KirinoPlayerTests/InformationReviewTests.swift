// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private final class ConversionGate: @unchecked Sendable {
  let entered = DispatchSemaphore(value: 0)
  let release = DispatchSemaphore(value: 0)
}
extension InformationExecutor {
  fileprivate func hold(_ gate: ConversionGate) {
    gate.entered.signal()
    _ = gate.release.wait(timeout: .now() + 3)
  }
}
final class InformationReviewTests: XCTestCase, @unchecked Sendable {
  func testSubtitleTagChangeRefreshesCachedTrackContent() async throws {
    let publication = try publication()
    let executor = InformationExecutor()
    for tag: UInt8 in [0, 1] {
      let track = PlaybackTrack(
        id: .fixture(100), kind: .caption, codec: .b62, captionSubtitleTag: tag)
      let raw = TrackInformationSnapshot(
        observation: publication.stamp.observation,
        revision: UInt64(tag) + 1, tracks: [track], audioSelection: .initial,
        videoSelection: .initialVideo)
      let value = await executor.trackContent(raw, publication: publication)
      XCTAssertEqual(value.tracks.first?.captionSubtitleTag, tag)
    }
  }

  private func publication() throws -> NativeInformationPublication {
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    config.max_snapshot_bytes = 256 * 1024
    var handle: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &handle), KIRINO_OK)
    let analysis = try XCTUnwrap(handle)
    defer { kirino_analysis_destroy(analysis) }
    var fixture = InformationFixture()
    fixture.headers()
    fixture.events()
    XCTAssertEqual(fixture.feed(analysis, offset: 0), KIRINO_OK)
    var summary = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(analysis, &summary), KIRINO_OK)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
    return .init(
      generation: 1, summary: summary, format: InputFormatInformation(.init()),
      time: RecordingTimeInformation(.init()),
      si: NativeSIInformation(adopting: try XCTUnwrap(snapshot)), clock: nil)
  }
  func testStateOnlyServicesShareArraysAndRetainMetadataQuota() async throws {
    let publication = try publication()
    let si = try XCTUnwrap(publication.si?.handle)
    let raw = await InformationExecutor().services(publication)
    let first = SemanticInformation.services(raw)
    let before = kirino_si_available_copied_bytes(si)
    let pointer = first.services.withUnsafeBufferPointer { $0.baseAddress }
    var held: [ServiceContentValue] = []
    for index in 0..<20 {
      let lease = try XCTUnwrap(InformationStorage(si: si, bytes: 4096))
      let snapshot = ServiceInformationSnapshot(
        stamp: raw.stamp, state: .available,
        programState: .available, services: raw.services, programs: raw.programs,
        storage: lease, publishedServices: .init(state: .available, reasons: UInt32(index)))
      let value = SemanticInformation.services(snapshot, sharing: first)
      XCTAssertEqual(value.services.withUnsafeBufferPointer { $0.baseAddress }, pointer)
      XCTAssertEqual(value.stateReasons, UInt32(index))
      held.append(value)
    }
    XCTAssertLessThanOrEqual(kirino_si_available_copied_bytes(si), before - 20 * 4096)
    XCTAssertFalse(held.first!.programs.isEmpty)
    held.removeAll()
    XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
  }
  func testRetryDeadlineFollowsLatestReleaseWithoutQueuingAnotherJob() {
    var retry = InformationRetryDeadline()
    let start = ContinuousClock.now
    XCTAssertTrue(retry.request(now: start))
    XCTAssertFalse(retry.request(now: start + .milliseconds(105)))
    XCTAssertEqual(retry.take(now: start + .milliseconds(110)), .waiting(.milliseconds(105)))
    XCTAssertEqual(retry.take(now: start + .milliseconds(215)), .ready)
    XCTAssertEqual(retry.take(now: start + .milliseconds(216)), .cancelled)
    XCTAssertTrue(retry.request(now: start + .milliseconds(300)))
    retry.cancel()
    XCTAssertEqual(retry.take(now: start + .seconds(1)), .cancelled)
  }
  func testLargeTrackReplacementDoesNotPinTheOldReservation() async throws {
    let publication = try publication()
    let executor = InformationExecutor()
    let languages = (0..<700).map { _ in
      var native = KirinoLanguageView()
      native.code = (101, 110, 103)
      return TrackLanguage(native)
    }
    func raw(_ id: Int) -> TrackInformationSnapshot {
      .init(
        observation: publication.stamp.observation, revision: UInt64(id),
        tracks: [.init(id: .fixture(id), kind: .audio, codec: .aac, languages: languages)],
        audioSelection: .initial, videoSelection: .initialVideo)
    }
    var first: TrackInformationValue? = await executor.trackContent(
      raw(100), publication: publication)
    XCTAssertEqual(first?.state, .available)
    let refused = await executor.trackContent(raw(101), publication: publication)
    XCTAssertEqual(refused.state, .limited)
    first = nil
    let recovered = await executor.trackContent(raw(101), publication: publication)
    XCTAssertEqual(recovered.state, .available)
    XCTAssertEqual(recovered.tracks.first?.languages.count, 700)
  }
  func testLargeTrackLanguageCatalogsReachQuotaAndRecover() async throws {
    let publication = try publication()
    let si = try XCTUnwrap(publication.si?.handle)
    let before = kirino_si_available_copied_bytes(si)
    let executor = InformationExecutor()
    var held: [TrackInformationValue] = []
    for index in 0..<20 {
      let languages = (0..<128).map { n in
        var native = KirinoLanguageView()
        native.code = (101, 110, 103)
        native.audio_type = UInt8(truncatingIfNeeded: n)
        return TrackLanguage(native)
      }
      let track = PlaybackTrack(
        id: .fixture(index + 100), kind: .audio, codec: .aac, languages: languages)
      let raw = TrackInformationSnapshot(
        observation: publication.stamp.observation, revision: UInt64(index),
        tracks: [track], audioSelection: .initial, videoSelection: .initialVideo)
      held.append(await executor.trackContent(raw, publication: publication))
    }
    let admitted = held.filter { $0.state == .available }.count
    XCTAssertGreaterThan(admitted, 0)
    XCTAssertLessThan(admitted, 10)
    XCTAssertTrue(held.contains { $0.state == .limited })
    XCTAssertEqual(held.first?.tracks.first?.languages.count, 128)
    await executor.reset()
    held.removeAll()
    XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
  }
  func testSelectionOnlyTracksShareReservedArrayAndReleaseQuota() async throws {
    let publication = try publication()
    let si = try XCTUnwrap(publication.si?.handle)
    let before = kirino_si_available_copied_bytes(si)
    let executor = InformationExecutor()
    let tracks = [PlaybackTrack(id: .fixture(100), kind: .audio, codec: .aac)]
    let disabled = SelectionSnapshot(
      requested: .disabled, dualMono: nil, requestedRevision: 1,
      appliedRevision: 1, appliedTrack: nil, availability: .disabled, reason: nil)
    var held: [TrackInformationValue] = []
    for index in 0..<100 {
      let raw = TrackInformationSnapshot(
        observation: publication.stamp.observation, revision: UInt64(index),
        tracks: tracks, audioSelection: index % 2 == 0 ? .initial : disabled,
        videoSelection: .initialVideo)
      let value = await executor.trackContent(raw, publication: publication)
      if let previous = held.last {
        XCTAssertEqual(
          value.tracks.withUnsafeBufferPointer { $0.baseAddress },
          previous.tracks.withUnsafeBufferPointer { $0.baseAddress })
        XCTAssertNotEqual(value.audioSelection, previous.audioSelection)
      }
      held.append(value)
    }
    let charged = kirino_si_available_copied_bytes(si)
    XCTAssertLessThan(charged, before)
    await executor.reset()
    XCTAssertEqual(kirino_si_available_copied_bytes(si), charged)
    XCTAssertEqual(held.first?.tracks.first?.codec, .aac)
    held.removeAll()
    XCTAssertEqual(kirino_si_available_copied_bytes(si), before)
  }
  @OutputActor func testMissingNativePublicationIsWokenAfterQuotaRelease() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let observation = try await session.observeInformation([.services])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    let before = worker.requestedInformationCount
    let executor = await session.observationExecutor
    executor.invalidations.signal()
    let deadline = ContinuousClock.now + .seconds(1)
    while worker.requestedInformationCount == before && ContinuousClock.now < deadline {
      await Task.yield()
    }
    XCTAssertGreaterThan(worker.requestedInformationCount, before)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testSuspendedReconciliationCannotRollProgressBack() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let generation = await session.generation
    let sample = try SyntheticSamples.audio()
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .audio,
          trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 19200), generation: generation
      ))
    try await session.play()
    await session.pause()
    backend.currentTime = .zero
    _ = await session.position()
    let gate = ConversionGate()
    let executor = await session.observationExecutor
    let held = Task.detached { await executor.hold(gate) }
    XCTAssertEqual(gate.entered.wait(timeout: .now() + 1), .success)
    let observation = try await session.observeInformation([.services, .progress])
    try await Task.sleep(for: .milliseconds(20))
    backend.currentTime = CMTime(seconds: 2, preferredTimescale: 1000)
    let newer = await session.position()
    await session.informationProgressChanged(newer)
    let reading = Task {
      var iterator = observation.makeAsyncIterator()
      return try await iterator.next()
    }
    try await Task.sleep(for: .milliseconds(20))
    gate.release.signal()
    await held.value
    let reconciliation = await session.informationReconciliation
    await reconciliation?.value
    let baseline = try await reading.value
    let received = baseline?.values.compactMap {
      if case .progress(let value) = $0 { value } else { nil }
    }.first
    XCTAssertEqual(received?.mediaTime, newer.mediaTime)
    await observation.cancel()
    await session.stop()
  }
  func testResourceLossRemainsVisibleInPublishedValidity() throws {
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    config.max_sections = 3
    var handle: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &handle), KIRINO_OK)
    let analysis = try XCTUnwrap(handle)
    defer { kirino_analysis_destroy(analysis) }
    var fixture = InformationFixture()
    fixture.headers()
    fixture.events()
    XCTAssertEqual(fixture.feed(analysis, offset: 0), KIRINO_OK)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
    let si = try XCTUnwrap(snapshot)
    defer { kirino_si_snapshot_release(si) }
    let view = try XCTUnwrap(kirino_si_snapshot_view(si)).pointee
    XCTAssertNotEqual(
      (view.published_services.reasons | view.published_events.reasons)
        & UInt32(KIRINO_ACQUISITION_REASON_LIMIT), 0)
  }
  func testPartialRetransmissionDoesNotChangePublishedServices() async throws {
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    var handle: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &handle), KIRINO_OK)
    let analysis = try XCTUnwrap(handle)
    defer { kirino_analysis_destroy(analysis) }
    let descriptors: [UInt8] = [0xf1, 200] + Array(repeating: 1, count: 200)
    let payload: [UInt8] =
      [
        0, 42, 0, 7, 1, 0x4e, 3, 232, 0x9e, 0x8b, 9, 0, 0, 0, 0x30, 0, 0x80,
        UInt8(descriptors.count),
      ] + descriptors
    let section = InformationFixture.section(0x4e, 100, payload, number: 0, last: 1)
    var fixture = InformationFixture()
    fixture.headers()
    fixture.add(0x12, section)
    fixture.add(
      0x12, InformationFixture.section(0x4e, 100, [0, 42, 0, 7, 1, 0x4e], number: 1, last: 1))
    XCTAssertEqual(fixture.feed(analysis, offset: 0), KIRINO_OK)
    let executor = InformationExecutor()
    func value() async throws -> ServiceContentValue {
      var snapshot: OpaquePointer?
      XCTAssertEqual(kirino_analysis_snapshot(analysis, 0, &snapshot), KIRINO_OK)
      var summary = KirinoAcquisitionSummary()
      XCTAssertEqual(kirino_analysis_query(analysis, &summary), KIRINO_OK)
      return await executor.serviceContent(
        .init(
          generation: 1, summary: summary,
          format: InputFormatInformation(.init()), time: RecordingTimeInformation(.init()),
          si: NativeSIInformation(adopting: try XCTUnwrap(snapshot)), clock: nil))
    }
    let before = try await value()
    var repeated = InformationFixture()
    repeated.continuity = fixture.continuity
    repeated.add(0x12, section)
    let first = Data(repeated.data.prefix(188))
    XCTAssertEqual(
      first.withUnsafeBytes {
        kirino_analysis_feed(
          analysis, $0.bindMemory(to: UInt8.self).baseAddress, first.count,
          UInt64(fixture.data.count))
      }, KIRINO_OK)
    inputAssertTrue(try await value() == before)
    var summary = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(analysis, &summary), KIRINO_OK)
    XCTAssertEqual(summary.events.state, KIRINO_ACQUISITION_PARTIAL)
    var offset = UInt64(fixture.data.count + first.count)
    let rest = Data(repeated.data.dropFirst(188))
    XCTAssertEqual(
      rest.withUnsafeBytes {
        kirino_analysis_feed(
          analysis, $0.bindMemory(to: UInt8.self).baseAddress, rest.count, offset)
      }, KIRINO_OK)
    offset += UInt64(rest.count)
    inputAssertTrue(try await value() == before)
    var newer = InformationFixture()
    newer.continuity = repeated.continuity
    newer.add(0x12, InformationFixture.section(0x4e, 100, payload, version: 1, number: 0, last: 1))
    let headerPacket = Data(newer.data.prefix(188))
    XCTAssertEqual(
      headerPacket.withUnsafeBytes {
        kirino_analysis_feed(
          analysis, $0.bindMemory(to: UInt8.self).baseAddress, headerPacket.count, offset)
      }, KIRINO_OK)
    offset += UInt64(headerPacket.count)
    inputAssertTrue(try await value() == before)
    var fragmentSummary = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(analysis, &fragmentSummary), KIRINO_OK)
    let remaining = Data(newer.data.dropFirst(188))
    XCTAssertEqual(
      remaining.withUnsafeBytes {
        kirino_analysis_feed(
          analysis, $0.bindMemory(to: UInt8.self).baseAddress, remaining.count, offset)
      }, KIRINO_OK)
    offset += UInt64(remaining.count)
    var tableSummary = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(analysis, &tableSummary), KIRINO_OK)
    XCTAssertEqual(fragmentSummary.events.state, tableSummary.events.state)
    XCTAssertGreaterThan(tableSummary.state_revision, fragmentSummary.state_revision)
    let incomplete = try await value()
    XCTAssertEqual(incomplete.programState, .partial)
    XCTAssertNotEqual(
      incomplete.programStateReasons & UInt32(KIRINO_ACQUISITION_REASON_INCOMPLETE), 0)
    XCTAssertEqual(incomplete.programs, before.programs)
    var complete = InformationFixture()
    complete.continuity = newer.continuity
    complete.add(
      0x12,
      InformationFixture.section(0x4e, 100, [0, 42, 0, 7, 1, 0x4e], version: 1, number: 1, last: 1))
    XCTAssertEqual(complete.feed(analysis, offset: offset), KIRINO_OK)
    offset += UInt64(complete.data.count)
    inputAssertTrue(try await value() == before)
    var conflict = InformationFixture()
    conflict.continuity = complete.continuity
    var different = payload
    different[6] = 4
    conflict.add(
      0x12, InformationFixture.section(0x4e, 100, different, version: 1, number: 0, last: 1))
    XCTAssertEqual(conflict.feed(analysis, offset: offset), KIRINO_OK)
    offset += UInt64(conflict.data.count)
    let conflicted = try await value()
    XCTAssertNotEqual(
      conflicted.programStateReasons & UInt32(KIRINO_ACQUISITION_REASON_CONFLICT), 0)
    var empty = InformationFixture()
    empty.continuity = conflict.continuity
    empty.events(version: 2, empty: true)
    XCTAssertEqual(empty.feed(analysis, offset: offset), KIRINO_OK)
    offset += UInt64(empty.data.count)
    inputAssertEqual(try await value().programState, .absent)
    inputAssertTrue(try await value().programs.isEmpty)
    XCTAssertEqual(kirino_analysis_begin_epoch(analysis, offset, nil), KIRINO_OK)
    inputAssertEqual(try await value().state, .unobserved)
    inputAssertTrue(try await value().services.isEmpty)

  }
}
