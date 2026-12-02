// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTDVRRecordingOriginBridgeTests: XCTestCase, @unchecked Sendable {
  private func observe(
    _ opened: OpenedRawInput, analysis: NativeAnalysis, requiringDate: Bool = true
  ) throws -> NativeRecordingOrigin {
    let native = try NativeInput(opened.driver)
    var source = native.source
    var inputConfig = KirinoInputConfig()
    inputConfig.identity = opened.identity.handle
    var input: OpaquePointer?
    XCTAssertEqual(kirino_input_create(&source, &inputConfig, &input), KIRINO_OK)
    let classified = try XCTUnwrap(input)
    defer {
      kirino_input_release(classified)
      withExtendedLifetime(native) {}
    }
    var config = KirinoDemuxConfig()
    config.observer = analysis.handle
    config.max_prepare_bytes = 1 << 20
    config.max_prepare_milliseconds = 1000
    let clock = opened.dvrClock?.native
    var demux: OpaquePointer?
    let status: KirinoStatus
    if var binding = clock {
      status = withUnsafePointer(to: &binding) {
        config.dvr_clock = $0
        return kirino_demux_open_input(classified, &config, &demux, nil)
      }
    } else {
      status = kirino_demux_open_input(classified, &config, &demux, nil)
    }
    XCTAssertEqual(status, KIRINO_OK)
    let parser = try XCTUnwrap(demux)
    defer { kirino_demux_destroy(parser) }
    for _ in 0..<64 {
      var packet: OpaquePointer?
      let status = kirino_demux_next(parser, &packet)
      if let packet { kirino_packet_release(packet) }
      if let origin = NativeRecordingOrigin(analysis: analysis.handle),
        origin.information.estimatedDate != nil || (!requiringDate && status == KIRINO_OK)
      {
        return origin
      }
      if status == KIRINO_END { break }
      XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
    }
    return try XCTUnwrap(NativeRecordingOrigin(analysis: analysis.handle))
  }

  func testPreparedEntryCarriesKnownLiveOriginUntilTargetParserConfirms() async throws {
    let bytes = MMTApplicationLiveFixture(entry: .broadcast)
      .recording(groups: 1..<5, applications: false)
    let server = try HTTPFixtureServer(.persistent, body: bytes)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let live = try PreparedSource(sharedLive: input)
    let raw = try await live.open(purpose: .prepare)
    defer { raw.driver.cancel() }
    let liveAnalysis = try live.mediaAnalysis(for: raw, transport: .mmt)
    let origin = try observe(raw, analysis: liveAnalysis)
    let date = try XCTUnwrap(origin.information.estimatedDate)
    XCTAssertTrue(live.adoptRecordingOrigin(origin, connection: raw.connection))
    let configuration = DVRConfiguration(
      buffers: .init(
        pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20))
    let scope = try NativeDVRScope(configuration: configuration, input: input)
    let owner = try DVRSession(configuration: configuration)
    XCTAssertEqual(
      kirino_dvr_bind_source(
        scope.handle,
        KirinoSourceID(value: raw.sourceID.value), raw.connection, raw.connection, nil), KIRINO_OK)
    XCTAssertEqual(
      bytes.withUnsafeBytes {
        kirino_dvr_feed(
          scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
          $0.count, 0, nil)
      }, KIRINO_OK)
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    // Entry requires an actual input coordinate, unlike a time-only seek.
    let position = try XCTUnwrap(snapshot.ranges.first).end
    let ticket = try PreparedDVREntry(
      owner: owner, input: input, scope: scope,
      position: position,
      reception: .init(
        receptionID: raw.connection,
        connectionRevision: raw.connection), receiverGeneration: 1,
      status: .init(
        native: scope.statusValue(), lifecycle: .receiving,
        captureActive: true, lastReceiveEnd: nil), retaining: live)
    defer { ticket.abortIfPrepared() }
    let committed = try ticket.commit()
    XCTAssertEqual(kirino_dvr_finish(scope.handle, KIRINO_DVR_INPUT_ENDED, nil), KIRINO_OK)
    let entry = committed.source
    XCTAssertNil(entry.recordingStart.estimatedDate)
    let opened = try await entry.open(purpose: .dvrPlayback)
    defer { opened.driver.cancel() }
    let analysis = try entry.mediaAnalysis(for: opened, transport: .mmt)
    XCTAssertNil(NativeRecordingOrigin(analysis: analysis.handle)?.information.estimatedDate)
    let confirmed = try observe(opened, analysis: analysis)
    XCTAssertEqual(confirmed.information.estimatedDate, date)
    XCTAssertEqual(confirmed.information.sourceID, scope.identity.id)
    XCTAssertTrue(
      entry.adoptRecordingOrigin(
        confirmed,
        timeline: opened.dvrClock?.mmtTimelineOrigin, connection: opened.connection))
    XCTAssertEqual(entry.recordingStart.estimatedDate, date)
  }

  func testReturningToLiveKeepsKnownHistoryOriginPrivateForSameDVRReentry() async throws {
    let fixture = MMTApplicationLiveFixture(entry: .broadcast)
    let server = try HTTPFixtureServer(
      .persistent,
      body: fixture.recording(groups: 1..<5, applications: false))
    let gate = DVRHeaderGate()
    let input = try LiveInputSession(
      request: .init(
        url: server.url, kind: .live,
        headers: { await gate.headers() }),
      configuration: .init(maxTotalBytes: 256 << 20))
    let live = try PreparedSource(sharedLive: input)
    let owner = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20),
        resourceLimits: .init(maxTotalBytes: 64 << 20)))
    let opening = Task { try await live.open(purpose: .prepare) }
    let capturing = Task { try await owner.start(input) }
    addTeardownBlock {
      await gate.release()
      if let raw = try? await opening.value {
        raw.driver.cancel()
        await raw.driver.join()
      }
      _ = await owner.cancel()
      server.stop()
    }
    let attachDeadline = ContinuousClock.now + .seconds(2)
    while await input.statistics().reservedBytes < (64 << 20) + 65536 + 2 * 262144,
      ContinuousClock.now < attachDeadline
    { await Task.yield() }
    let attachedBytes = await input.statistics().reservedBytes
    XCTAssertGreaterThanOrEqual(attachedBytes, (64 << 20) + 65536 + 2 * 262144)
    await gate.release()
    let raw = try await opening.value
    try await capturing.value
    let rawAnalysis = try live.mediaAnalysis(for: raw, transport: .mmt)
    let rawOrigin = try observe(raw, analysis: rawAnalysis)
    let date = try XCTUnwrap(rawOrigin.information.estimatedDate)
    XCTAssertTrue(live.adoptRecordingOrigin(rawOrigin, connection: raw.connection))
    let deadline = ContinuousClock.now + .seconds(2)
    var snapshot = try await owner.snapshot()
    while snapshot.ranges.isEmpty, ContinuousClock.now < deadline {
      await Task.yield()
      snapshot = try await owner.snapshot()
    }
    let ticket = try await owner.prepareEntry(
      at: XCTUnwrap(snapshot.ranges.first).end,
      retaining: live)
    let committed = try ticket.commit()
    // enterDVR returns an unopened source; playDVR then creates its reader.
    let firstEnd = try XCTUnwrap(snapshot.ranges.first).end.time
    let firstPosition = try snapshot.position(
      in: 0,
      at: .init(
        value: firstEnd.value - 1, timescale: firstEnd.timescale))
    let firstPayload = try await owner.playbackSource(at: firstPosition)
    let history = PreparedSource(dvr: firstPayload, retaining: committed.source)
    let opened = try await history.open(purpose: .dvrPlayback)
    defer { opened.driver.cancel() }
    let analysis = try history.mediaAnalysis(for: opened, transport: .mmt)
    let known = try observe(opened, analysis: analysis)
    XCTAssertEqual(known.information.estimatedDate, date)
    XCTAssertTrue(
      history.adoptRecordingOrigin(
        known,
        timeline: opened.dvrClock?.mmtTimelineOrigin, connection: opened.connection))
    let before = await owner.status()
    raw.driver.cancel()
    await raw.driver.join()
    let returned = try await history.open(purpose: .liveReconnect)
    defer { returned.driver.cancel() }
    XCTAssertEqual(returned.sourceID, raw.sourceID)
    XCTAssertNil(returned.dvrClock)
    XCTAssertFalse(history.isDVR)
    XCTAssertNil(
      history.recordingStart.estimatedDate,
      "History metadata must not be published under the raw live source")
    server.sendLive(fixture.recording(groups: 5..<8, applications: false))
    let returnedAnalysis = try history.mediaAnalysis(for: returned, transport: .mmt)
    let unknown = try observe(returned, analysis: returnedAnalysis, requiringDate: false)
    XCTAssertEqual(unknown.information.sourceID, raw.sourceID)
    XCTAssertNil(unknown.information.estimatedDate)
    XCTAssertTrue(history.adoptRecordingOrigin(unknown, connection: returned.connection))
    XCTAssertNil(history.recordingStart.estimatedDate)
    let after = await owner.status()
    XCTAssertEqual(after.dvrID, before.dvrID)
    XCTAssertEqual(after.receptionID, before.receptionID)
    XCTAssertEqual(after.connectionRevision, before.connectionRevision)
    let nextSnapshot = try await owner.snapshot()
    let nextTicket = try await owner.prepareEntry(
      at: XCTUnwrap(nextSnapshot.ranges.first).end,
      retaining: history)
    let reentered = try nextTicket.commit().source
    XCTAssertEqual(
      reentered.recordingStart.estimatedDate, date,
      "The unopened entry source must recover same-history metadata")
    let nextEnd = try XCTUnwrap(nextSnapshot.ranges.first).end.time
    let nextPosition = try nextSnapshot.position(
      in: 0,
      at: .init(
        value: nextEnd.value - 1, timescale: nextEnd.timescale))
    let nextPayload = try await owner.playbackSource(at: nextPosition)
    // Exercise cache admission only; these deliberately mismatched payloads
    // are never opened and do not require additional input or decoders.
    func changedPayload(
      owner: DVRSession? = nil, scope: NativeDVRScope? = nil,
      requested: DVRPosition? = nil, clock: DVRClockBinding? = nil,
      reception: DVRReceptionScope? = nil
    ) -> DVRPlaybackSource {
      DVRPlaybackSource(
        owner: owner ?? nextPayload.owner, input: nextPayload.input,
        scope: scope ?? nextPayload.scope, reader: nextPayload.reader,
        requested: requested ?? nextPayload.requested, accessPoint: nextPayload.accessPoint,
        clock: clock ?? nextPayload.clock, reception: reception ?? nextPayload.reception)
    }
    let otherOwner = try DVRSession(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20)))
    let otherScope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20),
        resourceLimits: .init(maxTotalBytes: 64 << 20)), input: input)
    var otherEpoch = nextPayload.requested.native
    otherEpoch.timeline_epoch += 1
    var otherService = nextPayload.requested.native
    otherService.service.value += 1
    var otherTimeline = nextPayload.clock.native
    otherTimeline.tlv.timeline_origin_us += 1
    let rejected: [(String, DVRPlaybackSource)] = [
      ("owner", changedPayload(owner: otherOwner)),
      ("scope", changedPayload(scope: otherScope)),
      (
        "reception",
        changedPayload(
          reception: .init(
            receptionID: nextPayload.reception.receptionID + 1,
            connectionRevision: nextPayload.reception.connectionRevision))
      ),
      (
        "connection",
        changedPayload(
          reception: .init(
            receptionID: nextPayload.reception.receptionID,
            connectionRevision: nextPayload.reception.connectionRevision + 1))
      ),
      ("epoch", changedPayload(requested: DVRPosition(otherEpoch))),
      ("service", changedPayload(requested: DVRPosition(otherService))),
      ("timeline", changedPayload(clock: DVRClockBinding(otherTimeline))),
    ]
    for (mismatch, payload) in rejected {
      XCTAssertNil(
        PreparedSource(dvr: payload, retaining: history).recordingStart.estimatedDate,
        "Live-held history cache must reject a different \(mismatch)")
      XCTAssertNil(
        PreparedSource(dvr: payload, retaining: reentered).recordingStart.estimatedDate,
        "Unopened entry relay must reject a different \(mismatch)")
    }
    let reentry = PreparedSource(dvr: nextPayload, retaining: reentered)
    XCTAssertEqual(
      reentry.recordingStart.estimatedDate, date,
      "A same-history reentry must retain the confirmed history origin after a raw unknown publication"
    )
    let nextOpened = try await reentry.open(purpose: .dvrPlayback)
    defer { nextOpened.driver.cancel() }
    let nextAnalysis = try reentry.mediaAnalysis(for: nextOpened, transport: .mmt)
    // Bound the unknown path too, so the RED run cannot wait on live input.
    let scope = try XCTUnwrap(reentry.currentDVR?.scope)
    XCTAssertEqual(kirino_dvr_finish(scope.handle, KIRINO_DVR_INPUT_ENDED, nil), KIRINO_OK)
    let restored = try observe(nextOpened, analysis: nextAnalysis)
    XCTAssertEqual(restored.information.estimatedDate, date)
  }

  func testKnownLiveOriginIsPrivateUntilTargetParserConfirmsAndSurvivesImmediateSeek() async throws
  {
    let bytes = MMTApplicationLiveFixture(entry: .broadcast)
      .recording(groups: 1..<5, applications: false)
    let server = try HTTPFixtureServer(.persistent, body: bytes)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let live = try PreparedSource(sharedLive: input)
    let raw = try await live.open(purpose: .prepare)
    defer { raw.driver.cancel() }
    let liveAnalysis = try live.mediaAnalysis(for: raw, transport: .mmt)
    let origin = try observe(raw, analysis: liveAnalysis)
    let date = try XCTUnwrap(origin.information.estimatedDate)
    XCTAssertFalse(live.adoptRecordingOrigin(origin, connection: raw.connection + 1))
    XCTAssertTrue(live.adoptRecordingOrigin(origin, connection: raw.connection))
    var limits = DVRResourceLimits()
    limits.readers = 8  // Keep each transition alive while checking its successor.
    let configuration = DVRConfiguration(
      buffers: .init(
        pastBufferBytes: 1 << 20, futureBufferBytes: 1 << 20), resourceLimits: limits)
    let scope = try NativeDVRScope(configuration: configuration, input: input)
    let owner = try DVRSession(configuration: configuration)
    XCTAssertEqual(
      kirino_dvr_bind_source(
        scope.handle,
        KirinoSourceID(value: raw.sourceID.value), raw.connection, raw.connection, nil), KIRINO_OK)
    XCTAssertEqual(
      bytes.withUnsafeBytes {
        kirino_dvr_feed(
          scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
          $0.count, 0, nil)
      }, KIRINO_OK)
    XCTAssertEqual(kirino_dvr_finish(scope.handle, KIRINO_DVR_INPUT_ENDED, nil), KIRINO_OK)
    let snapshot = try scope.snapshot(lifecycle: .finished)
    let begin = try XCTUnwrap(snapshot.ranges.first).begin
    let position = try snapshot.position(
      in: 0,
      at: .init(
        value: begin.time.value + Int64(begin.time.timescale), timescale: begin.time.timescale))
    func payload(connection: UInt64 = raw.connection) throws -> DVRPlaybackSource {
      var request = position.native
      var result = KirinoDVRReaderResult()
      XCTAssertEqual(kirino_dvr_reader_create(scope.handle, &request, &result, nil), KIRINO_OK)
      XCTAssertEqual(result.reason, KIRINO_DVR_AVAILABLE)
      return DVRPlaybackSource(
        owner: owner, input: input, scope: scope,
        reader: NativeDVRReader(handle: try XCTUnwrap(result.reader), scope: scope),
        requested: position, accessPoint: DVRPosition(result.access_point),
        clock: DVRClockBinding(result.clock),
        reception: .init(
          receptionID: raw.connection, connectionRevision: connection))
    }
    let entry = PreparedSource(dvr: try payload(), retaining: live)
    XCTAssertNil(entry.recordingStart.estimatedDate)
    // Seek before the entry reader is opened or has published target metadata.
    let unconfirmed = PreparedSource(dvr: try payload(), retaining: entry)
    XCTAssertNil(unconfirmed.recordingStart.estimatedDate)
    let pendingInput = try await unconfirmed.open(purpose: .dvrPlayback)
    defer { pendingInput.driver.cancel() }
    let pendingAnalysis = try unconfirmed.mediaAnalysis(for: pendingInput, transport: .mmt)
    let pendingPublication = try XCTUnwrap(NativeRecordingOrigin(analysis: pendingAnalysis.handle))
    XCTAssertNil(pendingPublication.information.estimatedDate)
    XCTAssertTrue(
      unconfirmed.adoptRecordingOrigin(
        pendingPublication,
        connection: pendingInput.connection))
    let seek = PreparedSource(dvr: try payload(), retaining: unconfirmed)
    XCTAssertNil(seek.recordingStart.estimatedDate)
    let opened = try await seek.open(purpose: .dvrPlayback)
    defer { opened.driver.cancel() }
    let analysis = try seek.mediaAnalysis(for: opened, transport: .mmt)
    XCTAssertNil(seek.recordingStart.estimatedDate)
    let confirmed = try observe(opened, analysis: analysis)
    XCTAssertEqual(confirmed.information.estimatedDate, date)
    XCTAssertEqual(confirmed.information.sourceID, scope.identity.id)
    XCTAssertNotEqual(confirmed.information.sourceID, origin.information.sourceID)
    XCTAssertTrue(
      seek.adoptRecordingOrigin(
        confirmed,
        timeline: opened.dvrClock?.mmtTimelineOrigin, connection: opened.connection))
    let retained = PreparedSource(dvr: try payload(), retaining: seek)
    XCTAssertEqual(retained.recordingStart.estimatedDate, date)
    let wrongConnection = PreparedSource(
      dvr: try payload(connection: raw.connection + 1), retaining: live)
    let foreign = try await wrongConnection.open(purpose: .dvrPlayback)
    defer { foreign.driver.cancel() }
    let unknown = try wrongConnection.mediaAnalysis(for: foreign, transport: .mmt)
    XCTAssertNil(wrongConnection.recordingStart.estimatedDate)
    // Wrong scope must not become a copied raw publication before parser input.
    XCTAssertNil(NativeRecordingOrigin(analysis: unknown.handle)?.information.estimatedDate)
    // A dated target publication without the reader's exact MMT timeline
    // is not yet reusable by the ordinary history-to-history seed path.
    let targetTimeline = try XCTUnwrap(opened.dvrClock?.mmtTimelineOrigin)
    let timelines: [Int64?] = [nil, targetTimeline + 1]
    for suppliedTimeline in timelines {
      let first = PreparedSource(dvr: try payload(), retaining: live)
      let firstInput = try await first.open(purpose: .dvrPlayback)
      defer { firstInput.driver.cancel() }
      let firstAnalysis = try first.mediaAnalysis(for: firstInput, transport: .mmt)
      let dated = try observe(firstInput, analysis: firstAnalysis)
      XCTAssertEqual(dated.information.estimatedDate, date)
      XCTAssertTrue(
        first.adoptRecordingOrigin(
          dated, timeline: suppliedTimeline,
          connection: firstInput.connection))
      let following = PreparedSource(dvr: try payload(), retaining: first)
      XCTAssertNil(following.recordingStart.estimatedDate)
      let followingInput = try await following.open(purpose: .dvrPlayback)
      defer { followingInput.driver.cancel() }
      let followingAnalysis = try following.mediaAnalysis(for: followingInput, transport: .mmt)
      let repaired = try observe(followingInput, analysis: followingAnalysis)
      XCTAssertEqual(
        repaired.information.estimatedDate, date,
        "Unusable target timeline \(String(describing: suppliedTimeline)) must not discard the private raw admission"
      )
    }
  }
}
