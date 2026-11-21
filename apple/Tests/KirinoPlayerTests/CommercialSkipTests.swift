// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private func ranges(_ server: HTTPFixtureServer, from: Int) -> [(index: Int, start: Int, end: Int?)]
{
  server.requests.enumerated().dropFirst(from).compactMap { index, request in
    guard
      let line = request.components(separatedBy: "\r\n").first(where: {
        $0.lowercased().hasPrefix("range:")
      }),
      let spec = line.split(separator: "=").last
    else { return nil }
    let bounds = spec.split(separator: "-", omittingEmptySubsequences: false)
    guard let start = Int(bounds[0]) else { return nil }
    return (index, start, bounds.count > 1 ? Int(bounds[1]) : nil)
  }
}
private func probes(_ server: HTTPFixtureServer, from: Int) -> [(index: Int, start: Int, end: Int)]
{
  ranges(server, from: from).compactMap { r in r.end.map { (r.index, r.start, $0) } }
}
private func probeBytes(_ server: HTTPFixtureServer, from: Int) -> Int {
  let sent = server.bodyBytesSentByRequest
  return probes(server, from: from).reduce(0) { $0 + (sent[$1.index + 1] ?? 0) }
}
private func elapsed(_ seconds: Double) -> PlaybackTime {
  PlaybackTime(value: Int64(seconds * 90000), timescale: 90000, epoch: 0)
}

final class CommercialSkipTests: XCTestCase {
  private struct Fixture: Decodable {
    let silenceCentersMicroseconds: [Int64]
    let firstAudioPTSTicks: Int64
    let size: Int

    private enum CodingKeys: String, CodingKey {
      case silenceCentersMicroseconds = "silence_centers_us"
      case firstAudioPTSTicks = "first_audio_pts_ticks"
      case size
    }
  }
  private final class Rig: @unchecked Sendable {
    let session: PlaybackSession
    let backend: FakeOutput
    let server: HTTPFixtureServer?
    let detector: CommercialDetector
    let fixture: Fixture
    let origin: Double
    init(
      session: PlaybackSession, backend: FakeOutput, server: HTTPFixtureServer?,
      detector: CommercialDetector, fixture: Fixture, origin: Double
    ) {
      self.session = session
      self.backend = backend
      self.server = server
      self.detector = detector
      self.fixture = fixture
      self.origin = origin
    }
    var firstCenter: Double { Double(fixture.silenceCentersMicroseconds[0]) / 1e6 }
    var lastCenter: Double { Double(fixture.silenceCentersMicroseconds.last!) / 1e6 }
    var breakBytes: Int { fixture.size / 2 }
    func setClock(_ seconds: Double) async {
      await OutputActor.run {
        backend.currentTime = CMTime(seconds: seconds, preferredTimescale: 90000)
      }
    }
    func requestCount() -> Int { server?.requests.count ?? 0 }
    func epoch() async -> UInt64 { await session.position().epoch }
  }
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private var transportStream: URL {
    root.appendingPathComponent(".local/build/commercial-grid.ts")
  }
  private func gridFixture() throws -> Fixture {
    let json = try CommercialFixtures.transportStream("commercial-grid").deletingPathExtension()
      .appendingPathExtension("json")
    return try JSONDecoder().decode(Fixture.self, from: Data(contentsOf: json))
  }
  private func rig(
    http: Bool = true, pastBufferBytes: Int = 0,
    server make: ((Data) throws -> HTTPFixtureServer)? = nil
  ) async throws -> Rig {
    let fixture = try gridFixture()
    let data = try Data(contentsOf: transportStream, options: .alwaysMapped)
    let server = http ? try (make ?? { try HTTPFixtureServer(.range, body: $0) })(data) : nil
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock {
      await session.stop()
      server?.stop()
    }
    let source: PlaybackSource =
      http ? .http(HTTPRequest(url: server!.url, kind: .recording)) : .file(transportStream)
    let catalog = try await session.prepare(
      PlaybackSourceContext(source),
      buffering: .init(pastBufferBytes: pastBufferBytes, futureBufferBytes: 65536))
    let origin = try XCTUnwrap(catalog.capabilities.recordingTime?.observedStart).cmTime.seconds
    return Rig(
      session: session, backend: backend, server: server,
      detector: try XCTUnwrap(session.commercialDetector), fixture: fixture, origin: origin)
  }
  /// Plays through the silence at `center`, leaving the clock `past` seconds after it.
  private func hear(_ rig: Rig, center: Double? = nil, past: Double = 0.6) async throws {
    let center = center ?? rig.firstCenter
    _ = try await rig.session.seek(toElapsed: elapsed(center - rig.origin - 1), mode: .exact)
    try await rig.session.play()
    try await waitUntilAnchored(rig, center: center)
    await rig.setClock(center + past)
  }
  private func waitUntilAnchored(_ rig: Rig, center: Double) async throws {
    let us = Int64(center * 1e6)
    let deadline = ContinuousClock.now + .seconds(10)
    while !rig.detector.anchors(before: us + 5_000_000).contains(where: { abs($0 - us) < 200_000 })
    {
      guard ContinuousClock.now < deadline else {
        XCTFail("no anchor near \(center)")
        return
      }
      try await Task.sleep(for: .milliseconds(10))
    }
  }
  private func until(_ deadline: Duration = .seconds(5), _ condition: @Sendable () async -> Bool)
    async throws
  {
    let end = ContinuousClock.now + deadline
    while !(await condition()) {
      guard ContinuousClock.now < end else {
        XCTFail("condition not reached")
        return
      }
      try await Task.sleep(for: .milliseconds(10))
    }
  }
  private func skipping(_ rig: Rig) -> Task<CommercialSkipResult, Error> {
    Task { try await rig.session.skipCommercial() }
  }
  /// A walk stopped on a server that holds every response.
  private func heldWalk(_ rig: Rig) async throws -> (Task<CommercialSkipResult, Error>, Int) {
    let before = rig.requestCount()
    rig.server!.setResponseMode(fromIndex: before + 1, .rangeOpenDelayed)
    let task = skipping(rig)
    try await until { probes(rig.server!, from: before).count >= 1 }
    return (task, before)
  }
  private func assertStayed(
    _ result: CommercialSkipResult, _ outcome: CommercialSkipResult.Outcome,
    file: StaticString = #filePath, line: UInt = #line
  ) {
    XCTAssertEqual(result.outcome, outcome, file: file, line: line)
    XCTAssertNil(result.target, file: file, line: line)
  }

  func testSkipLandsOneSecondBeforeTheBreakEnd() async throws {
    let rig = try await rig()
    try await hear(rig)
    let result = try await rig.session.skipCommercial()
    guard case .skipped = result.outcome else { return XCTFail("\(result)") }
    let target = try XCTUnwrap(result.target).cmTime.seconds
    XCTAssertEqual(target, rig.lastCenter - 1.0, accuracy: 0.1, "target \(target)")
  }
  func testSkipReadsLessThanTheBreak() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    _ = try await rig.session.skipCommercial()
    let bytes = probeBytes(rig.server!, from: before)
    XCTAssertGreaterThan(bytes, 0)
    XCTAssertLessThan(bytes, rig.breakBytes)
  }
  func testProbeTransferEqualsTheRequestedRanges() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    _ = try await rig.session.skipCommercial()
    let sent = rig.server!.bodyBytesSentByRequest
    let list = probes(rig.server!, from: before)
    XCTAssertFalse(list.isEmpty)
    for probe in list {
      XCTAssertEqual(sent[probe.index + 1], probe.end - probe.start + 1, "\(probe)")
    }
  }
  func testPlaybackPastTheTargetDoesNotSeekBack() async throws {
    let rig = try await rig()
    try await hear(rig)
    let epoch = await rig.epoch()
    await rig.session.setCommercialSkipAfterWalk { await rig.setClock(rig.lastCenter + 1) }
    let result = try await rig.session.skipCommercial()
    assertStayed(result, .passed)
    let after = await rig.epoch()
    XCTAssertEqual(epoch, after)
  }
  func testConfigurationOutsideItsRangesIsRejected() async throws {
    let rig = try await rig()
    for window in [1.49, 4.01, .nan, .infinity] {
      do {
        try await rig.session.setCommercialSkip(.init(probeWindowSeconds: window))
        XCTFail("\(window) accepted")
      } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .invalidValue) }
    }
    try await rig.session.setCommercialSkip(.init(probeWindowSeconds: 4))
  }
  func testConfigurationReachesTheWalk() async throws {
    func walk(_ configuration: CommercialSkipConfiguration) async throws -> (
      sizes: [Int], effort: KirinoCommercialSearchEffort?
    ) {
      let rig = try await rig()
      try await rig.session.setCommercialSkip(configuration)
      try await hear(rig)
      let before = rig.requestCount()
      _ = try await rig.session.skipCommercial()
      let effort = await rig.session.lastCommercialWalkEffort
      await rig.session.stop()
      rig.server!.stop()
      return (probes(rig.server!, from: before).map { $0.end - $0.start }, effort)
    }
    let thorough = try await walk(.init(searchEffort: .thorough, probeWindowSeconds: 4))
    let wide = try await walk(.init(searchEffort: .economical, probeWindowSeconds: 4))
    let narrow = try await walk(.init(searchEffort: .economical, probeWindowSeconds: 1.5))
    XCTAssertEqual(thorough.effort, KIRINO_COMMERCIAL_SEARCH_THOROUGH)
    XCTAssertEqual(wide.effort, KIRINO_COMMERCIAL_SEARCH_ECONOMICAL)
    XCTAssertEqual(narrow.effort, KIRINO_COMMERCIAL_SEARCH_ECONOMICAL)
    // Effort does not change the first window, so this difference is the window's.
    XCTAssertGreaterThan(try XCTUnwrap(wide.sizes.first), try XCTUnwrap(narrow.sizes.first))
  }
  func testAutomaticEffortIsThoroughOnAFileAndEconomicalOverHTTP() async throws {
    for http in [true, false] {
      let rig = try await rig(http: http)
      try await hear(rig)
      _ = try await rig.session.skipCommercial()
      let effort = await rig.session.lastCommercialWalkEffort
      XCTAssertEqual(
        effort, http ? KIRINO_COMMERCIAL_SEARCH_ECONOMICAL : KIRINO_COMMERCIAL_SEARCH_THOROUGH)
      await rig.session.stop()
    }
  }
  func testOneWalkOpensOneURLSession() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = CommercialProbeReader.sessionsOpened.value
    _ = try await rig.session.skipCommercial()
    XCTAssertEqual(CommercialProbeReader.sessionsOpened.value - before, 1)
  }
  /// Lands a skip, so undo is set, and hears the last silence for another press.
  private func landedRig() async throws -> (Rig, UInt64) {
    let rig = try await rig()
    try await hear(rig)
    _ = try await rig.session.skipCommercial()
    let snapshot = await rig.session.commercialUndoSnapshot
    let undo = try XCTUnwrap(snapshot)
    try await waitUntilAnchored(rig, center: rig.lastCenter)
    await rig.setClock(rig.lastCenter + 0.6)
    return (rig, undo)
  }
  private func assertBlockedReadEnded(file: StaticString = #filePath, line: UInt = #line)
    async throws
  {
    let deadline = ContinuousClock.now + .seconds(5)
    while CommercialProbeReader.httpReadsEnded.value != CommercialProbeReader.httpReadsStarted.value
    {
      guard ContinuousClock.now < deadline else {
        return XCTFail("the blocked read did not end", file: file, line: line)
      }
      try await Task.sleep(for: .milliseconds(10))
    }
  }
  func testCancellationTable() async throws {
    func during(endsUndo: Bool = false, _ event: @escaping @Sendable (Rig) async throws -> Void)
      async throws
    {
      let (rig, undo) = try await landedRig()
      let (task, before) = try await heldWalk(rig)
      try await event(rig)
      let result = try await task.value
      assertStayed(result, .cancelled)
      // The server still holds the response, so only the cancel can end this read.
      try await assertBlockedReadEnded()
      let after = await rig.session.commercialUndoSnapshot
      XCTAssertEqual(after, endsUndo ? nil : undo)
      rig.server!.releaseDelayedBodies()
      XCTAssertEqual(probes(rig.server!, from: before).count, 1)
      await rig.session.stop()
      rig.server!.stop()
    }
    try await during { await $0.session.pause() }
    try await during(endsUndo: true) {
      $0.server!.setResponseMode(fromIndex: 1, nil)
      _ = try await $0.session.seek(toElapsed: elapsed(10), mode: .exact)
    }
    try await during {
      let catalog = await $0.session.catalogSnapshot
      let track = try XCTUnwrap(catalog?.tracks.first { $0.kind == .audio })
      try await $0.session.selectAudio(.specified(track.id))
    }
    try await during { await $0.session.simulateFailure() }
    try await during { await $0.session.stop() }
  }
  func testNewSourceClearsUndo() async throws {
    let (rig, _) = try await landedRig()
    await rig.session.stop()
    _ = try await rig.session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: rig.server!.url, kind: .recording))))
    let undo = await rig.session.commercialUndoSnapshot
    XCTAssertNil(undo)
  }
  func testInterruptionPauseCancelsAWalkAndAWait() async throws {
    func observe(_ rig: Rig) async throws -> (FakeAudioSession, AudioSessionObservation) {
      let (audio, observer) = await MainActor.run {
        let audio = FakeAudioSession()
        let observer = AudioSessionObservation(
          session: rig.session, audioSession: audio, policy: .manual)
        observer.startObserving()
        return (audio, observer)
      }
      try await until { await MainActor.run { audio.observerCount == 1 } }
      return (audio, observer)
    }
    do {
      let rig = try await rig()
      try await hear(rig)
      let (audio, observer) = try await observe(rig)
      let (task, _) = try await heldWalk(rig)
      let epoch = await rig.epoch()
      await MainActor.run { audio.send(.began(wasSuspended: false)) }
      assertStayed(try await task.value, .cancelled)
      try await assertBlockedReadEnded()
      let after = await rig.epoch()
      XCTAssertEqual(epoch, after)
      await MainActor.run { observer.stopObserving() }
      rig.server!.releaseDelayedBodies()
      await rig.session.stop()
    }
    let rig = try await rig()
    _ = try await rig.session.seek(toElapsed: elapsed(29), mode: .exact)
    try await rig.session.play()
    await rig.setClock(rig.origin + 31)
    let (audio, observer) = try await observe(rig)
    let task = skipping(rig)
    try await until { await rig.session.commercialSkipIsWaiting }
    await MainActor.run { audio.send(.began(wasSuspended: false)) }
    assertStayed(try await task.value, .cancelled)
    await MainActor.run { observer.stopObserving() }
  }
  func testSeekDuringThePressIsNotOverridden() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    await rig.session.setCommercialSkipAfterPosition {
      _ = try? await rig.session.seek(toElapsed: elapsed(10), mode: .exact)
    }
    do {
      _ = try await rig.session.skipCommercial()
      XCTFail("skip ran after the seek")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .cancelled) }
    XCTAssertTrue(probes(rig.server!, from: before).isEmpty)
    let position = await rig.session.position()
    XCTAssertEqual(try XCTUnwrap(position.elapsed).cmTime.seconds, 10, accuracy: 0.5)
  }
  func testPauseDuringThePressIsNotOverridden() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    await rig.session.setCommercialSkipAfterPosition { await rig.session.pause() }
    do {
      _ = try await rig.session.skipCommercial()
      XCTFail("skip ran after the pause")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .cancelled) }
    XCTAssertTrue(probes(rig.server!, from: before).isEmpty)
  }
  func testViewerSeekDuringTheLandingEndsUndo() async throws {
    let (rig, _) = try await firstLandingShort()
    await rig.session.setCommercialSkipAfterWalk {
      rig.server!.setResponseMode(fromIndex: rig.requestCount() + 1, .rangeOpenDelayed)
    }
    let task = skipping(rig)
    try await until { await rig.session.commercialSkipIsSeeking }
    rig.server!.setResponseMode(fromIndex: 1, nil)
    _ = try await rig.session.seek(toElapsed: elapsed(10), mode: .exact)
    assertStayed(try await task.value, .cancelled)
    let undo = await rig.session.commercialUndoSnapshot
    XCTAssertNil(undo)
  }
  /// A seek past the end of the recording, which the session refuses.
  private func assertSeekRejected(_ rig: Rig, file: StaticString = #filePath, line: UInt = #line)
    async throws
  {
    do {
      _ = try await rig.session.seek(toElapsed: elapsed(1_000_000), mode: .exact)
      XCTFail("seek accepted", file: file, line: line)
    } catch let failure as PlaybackFailure {
      XCTAssertEqual(failure, .invalidValue, file: file, line: line)
    }
  }
  private func releaseServer(_ rig: Rig) {
    rig.server!.setResponseMode(fromIndex: 1, nil)
    rig.server!.releaseDelayedBodies()
  }
  func testRejectedSeekDuringTheLandingKeepsItAndUndo() async throws {
    let (rig, undo) = try await firstLandingShort()
    await rig.session.setCommercialSkipAfterWalk {
      rig.server!.setResponseMode(fromIndex: rig.requestCount() + 1, .rangeOpenDelayed)
    }
    let task = skipping(rig)
    try await until { await rig.session.commercialSkipIsSeeking }
    try await assertSeekRejected(rig)
    // A cancelled landing stops the session from a task of its own.
    try await Task.sleep(for: .milliseconds(200))
    let seeking = await rig.session.commercialSkipIsSeeking
    XCTAssertTrue(seeking)
    let during = await rig.session.commercialUndoSnapshot
    XCTAssertEqual(during, undo)
    releaseServer(rig)
    let result = try await task.value
    guard case .skipped = result.outcome else { return XCTFail("\(result)") }
    XCTAssertNotNil(result.target)
    let state = await rig.session.state
    XCTAssertNotEqual(state, .idle)
  }
  func testRejectedSeekDuringWalkLeavesItRunning() async throws {
    let (rig, undo) = try await firstLandingShort()
    let (task, _) = try await heldWalk(rig)
    try await assertSeekRejected(rig)
    try await Task.sleep(for: .milliseconds(200))
    let walking = await rig.session.commercialSkipIsWalking
    XCTAssertTrue(walking)
    let during = await rig.session.commercialUndoSnapshot
    XCTAssertEqual(during, undo)
    releaseServer(rig)
    let result = try await task.value
    guard case .skipped = result.outcome else { return XCTFail("\(result)") }
    XCTAssertNotNil(result.target)
  }
  func testGrowingFileIsLimitedToItsKnownLengthAndShrinkingFileIsAChange() throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    addTeardownBlock { try? FileManager.default.removeItem(at: url) }
    try Data(repeating: 1, count: 100).write(to: url)
    let reader = try XCTUnwrap(CommercialProbeReader(source: .file(url), length: 100))
    var buffer = [UInt8](repeating: 0, count: 200)
    func read(offset: UInt64) -> (KirinoStatus, Int) {
      var received = 0
      let status = buffer.withUnsafeMutableBufferPointer {
        reader.read(offset: offset, count: 200, out: $0.baseAddress!, received: &received)
      }
      return (status, received)
    }
    let handle = try FileHandle(forWritingTo: url)
    defer { try? handle.close() }
    try handle.seekToEnd()
    try handle.write(contentsOf: Data(repeating: 2, count: 50))
    var outcome = read(offset: 90)
    XCTAssertEqual(outcome.0, KIRINO_OK)
    XCTAssertEqual(outcome.1, 10)
    outcome = read(offset: 100)
    XCTAssertEqual(outcome.0, KIRINO_OK)
    XCTAssertEqual(outcome.1, 0)
    try handle.truncate(atOffset: 99)
    XCTAssertEqual(read(offset: 0).0, KIRINO_SOURCE_CHANGED)
  }
  func testFailedLandingKeepsUndo() async throws {
    let (rig, undo) = try await firstLandingShort()
    await rig.session.setCommercialSkipAfterWalk {
      rig.server!.setResponseMode(fromIndex: rig.requestCount() + 1, .disconnectBeforeHeaders)
    }
    let result = try await rig.session.skipCommercial()
    XCTAssertEqual(result.outcome, .skipped(reason: .readFailed))
    XCTAssertNil(result.target)
    let after = await rig.session.commercialUndoSnapshot
    XCTAssertEqual(after, undo)
  }
  /// Lands at the first probed silence, then hears the next one, so another walk can land.
  private func firstLandingShort() async throws -> (Rig, UInt64) {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    rig.server!.setResponseMode(
      fromIndex: before + 2, through: before + 5, .disconnectBeforeHeaders)
    let first = try await rig.session.skipCommercial()
    XCTAssertEqual(first.outcome, .skipped(reason: .readFailed))
    let snapshot = await rig.session.commercialUndoSnapshot
    let undo = try XCTUnwrap(snapshot)
    let next = Double(rig.fixture.silenceCentersMicroseconds[2]) / 1e6
    try await waitUntilAnchored(rig, center: next)
    await rig.setClock(next + 0.6)
    return (rig, undo)
  }
  func testResultWithoutLandingKeepsUndo() async throws {
    let rig = try await rig()
    try await hear(rig)
    _ = try await rig.session.skipCommercial()
    let snapshot = await rig.session.commercialUndoSnapshot
    let undo = try XCTUnwrap(snapshot)
    // Hear the last silence, which has no further grid point.
    try await waitUntilAnchored(rig, center: rig.lastCenter)
    await rig.setClock(rig.lastCenter + 0.6)
    let result = try await rig.session.skipCommercial()
    assertStayed(result, .noBreakFound)
    let after = await rig.session.commercialUndoSnapshot
    XCTAssertEqual(after, undo)
  }
  func testLandingAddsOneRangeRequest() async throws {
    let rig = try await rig()
    try await hear(rig)
    let before = rig.requestCount()
    _ = try await rig.session.skipCommercial()
    let requests = ranges(rig.server!, from: before)
    let lastProbe = try XCTUnwrap(requests.lastIndex { $0.end != nil })
    XCTAssertEqual(Array(requests.suffix(from: lastProbe + 1)).count, 1, "\(requests)")
  }
  func testOrdinaryPlaybackIssuesNoProbeRequests() async throws {
    let rig = try await rig()
    try await hear(rig)
    try await until { await OutputActor.run { !rig.backend.videoPTS.isEmpty } }
    let before = rig.requestCount()
    try await Task.sleep(for: .milliseconds(300))
    XCTAssertEqual(rig.requestCount(), before)
    _ = try await rig.session.skipCommercial()
    XCTAssertFalse(probes(rig.server!, from: before).isEmpty)
  }
  func testProbeBytesDoNotEnterTheRecordingCache() async throws {
    let rig = try await rig(pastBufferBytes: 64 * 1024 * 1024)
    try await hear(rig)
    // Let playback reach the cache around the position.
    try await Task.sleep(for: .milliseconds(300))
    let position = rig.firstCenter + 0.6
    await rig.session.setCommercialSkipAfterWalk { await rig.setClock(rig.lastCenter + 1) }
    let before = rig.requestCount()
    let result = try await rig.session.skipCommercial()
    assertStayed(result, .passed)
    XCTAssertFalse(probes(rig.server!, from: before).isEmpty)
    await rig.setClock(position)
    await rig.session.pause()
    // The cache holds one contiguous range. A probe far ahead that entered
    // it would replace that range, and this seek would need the network.
    let requests = rig.requestCount()
    _ = try await rig.session.seek(toElapsed: elapsed(position - rig.origin), mode: .exact)
    XCTAssertEqual(rig.requestCount(), requests)
    let cache = await rig.session.inputCapabilities?.recordingCache
    XCTAssertEqual(cache, .hit)
  }
  func testNoRecentSilenceWaitsAndReadsNothing() async throws {
    let rig = try await rig()
    _ = try await rig.session.seek(toElapsed: elapsed(29), mode: .exact)
    try await rig.session.play()
    let center = rig.origin + 30
    await rig.setClock(center + 2)
    let before = rig.requestCount()
    let task = skipping(rig)
    try await until { await rig.session.commercialSkipIsWaiting }
    try await Task.sleep(for: .milliseconds(200))
    XCTAssertEqual(rig.requestCount(), before)
    // A silence on the grid: 30 s before the first real one.
    let fake = Int64(rig.firstCenter * 1e6) - 30_000_000
    feedSilence(rig.detector, at: fake - 200_000)
    await rig.setClock(Double(fake) / 1e6 + 1)
    let result = try await task.value
    guard case .skipped = result.outcome else { return XCTFail("\(result)") }
    XCTAssertFalse(probes(rig.server!, from: before).isEmpty)
  }
  func testNoSilenceWithin20SecondsIsNoBreakFound() async throws {
    let rig = try await rig()
    _ = try await rig.session.seek(toElapsed: elapsed(29), mode: .exact)
    try await rig.session.play()
    await rig.setClock(rig.origin + 31)
    let before = rig.requestCount()
    let task = skipping(rig)
    try await until { await rig.session.commercialSkipIsWaiting }
    await rig.setClock(rig.origin + 31 + 21)
    let result = try await task.value
    assertStayed(result, .noBreakFound)
    XCTAssertEqual(rig.requestCount(), before)
  }
  func testReadFailureLandsAtLastConfirmedOrStays() async throws {
    do {
      let rig = try await rig()
      try await hear(rig)
      let before = rig.requestCount()
      // The first probe reads, then the server fails every request.
      rig.server!.setResponseMode(
        fromIndex: before + 2, through: before + 5, .disconnectBeforeHeaders)
      let result = try await rig.session.skipCommercial()
      XCTAssertEqual(result.outcome, .skipped(reason: .readFailed))
      let target = try XCTUnwrap(result.target).cmTime.seconds
      XCTAssertEqual(target, rig.firstCenter + 30 - 1.0, accuracy: 0.1)
      await rig.session.stop()
    }
    let rig = try await rig()
    try await hear(rig)
    let epoch = await rig.epoch()
    let start = rig.requestCount()
    rig.server!.setResponseMode(fromIndex: start + 1, through: start + 4, .disconnectBeforeHeaders)
    let result = try await rig.session.skipCommercial()
    assertStayed(result, .noBreakFound)
    let after = await rig.epoch()
    XCTAssertEqual(epoch, after)
  }
  func testSourceLengthChangeFailsWithoutSeeking() async throws {
    let rig = try await rig()
    try await hear(rig)
    let epoch = await rig.epoch()
    rig.server!.setResponseMode(fromIndex: rig.requestCount() + 1, .reopenLength)
    let result = try await rig.session.skipCommercial()
    assertStayed(result, .sourceChanged)
    let after = await rig.epoch()
    XCTAssertEqual(epoch, after)
  }
  func testSourceEndDoesNotSeekToTheEnd() async throws {
    let rig = try await rig()
    // Fourth silence: grid points run out at the source end.
    let center = Double(rig.fixture.silenceCentersMicroseconds[4]) / 1e6
    try await hear(rig, center: center)
    let result = try await rig.session.skipCommercial()
    let target = try XCTUnwrap(result.target).cmTime.seconds
    XCTAssertLessThanOrEqual(target, rig.lastCenter)
    XCTAssertEqual(target, rig.lastCenter - 1.0, accuracy: 0.1)
  }
  func testUndoRequestsThePhysicalByteOffsetCapturedBeforeSkip() async throws {
    let rig = try await rig()
    try await hear(rig)
    let position = await rig.session.position()
    let byte = try XCTUnwrap(position.bytePosition).offset
    let result = try await rig.session.skipCommercial()
    XCTAssertNotNil(result.target)
    XCTAssertTrue(result.canUndo)
    inputAssertEqual(await rig.session.commercialUndoSnapshot, byte)
    let beforeUndo = rig.requestCount()
    try await rig.session.undoCommercialSkip()
    // Byte seeks open one range with the ordinary 4 MiB decode preroll.
    let requests = ranges(rig.server!, from: beforeUndo)
    XCTAssertEqual(requests.map(\.start), [max(0, Int(byte) - 4 * 1024 * 1024)])
    let undo = await rig.session.commercialUndoSnapshot
    XCTAssertNil(undo)
  }
  func testUndoSurvivesContinuedViewing() async throws {
    let rig = try await rig()
    try await hear(rig)
    let result = try await rig.session.skipCommercial()
    XCTAssertNotNil(result.target)
    await rig.setClock(rig.lastCenter + 30)
    let undo = await rig.session.commercialUndoSnapshot
    XCTAssertNotNil(undo)
    try await rig.session.undoCommercialSkip()
  }
  func testUserSeekClearsUndo() async throws {
    let rig = try await rig()
    try await hear(rig)
    _ = try await rig.session.skipCommercial()
    _ = try await rig.session.seek(toElapsed: elapsed(10), mode: .exact)
    let undo = await rig.session.commercialUndoSnapshot
    XCTAssertNil(undo)
    do {
      try await rig.session.undoCommercialSkip()
      XCTFail("undo after seek")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .invalidState) }
  }
  func testContinuationKeepsTheFirstByteOffset() async throws {
    let rig = try await rig()
    try await hear(rig)
    let position = await rig.session.position()
    let firstOffset = try XCTUnwrap(position.bytePosition).offset
    let before = rig.requestCount()
    // Land at the first probed silence, leaving the rest of the break on screen.
    rig.server!.setResponseMode(
      fromIndex: before + 2, through: before + 5, .disconnectBeforeHeaders)
    let first = try await rig.session.skipCommercial()
    XCTAssertEqual(first.outcome, .skipped(reason: .readFailed))
    let landed = try XCTUnwrap(first.target).cmTime.seconds
    let centers = rig.fixture.silenceCentersMicroseconds
    let next = Double(centers[2]) / 1e6
    XCTAssertGreaterThan(next, landed)
    try await waitUntilAnchored(rig, center: next)
    await rig.setClock(next + 0.6)
    let second = try await rig.session.skipCommercial()
    XCTAssertNotNil(second.target)
    XCTAssertTrue(second.canUndo)
    XCTAssertEqual(second.origin, first.origin)
    inputAssertEqual(await rig.session.commercialUndoSnapshot, firstOffset)
  }
  func testSecondRequestDuringWalkIsRejected() async throws {
    let rig = try await rig()
    try await hear(rig)
    let (task, _) = try await heldWalk(rig)
    do {
      _ = try await rig.session.skipCommercial()
      XCTFail("second skip accepted")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .invalidState) }
    await rig.session.pause()
    assertStayed(try await task.value, .cancelled)
  }
  func testUserSeekDuringWalkCancelsAndStays() async throws {
    let rig = try await rig()
    try await hear(rig)
    let (task, before) = try await heldWalk(rig)
    rig.server!.setResponseMode(fromIndex: 1, nil)
    _ = try await rig.session.seek(toElapsed: elapsed(10), mode: .exact)
    assertStayed(try await task.value, .cancelled)
    XCTAssertEqual(probes(rig.server!, from: before).count, 1)
  }
  func testPauseDuringWalkCancelsAndStays() async throws {
    let rig = try await rig()
    try await hear(rig)
    let (task, _) = try await heldWalk(rig)
    let epoch = await rig.epoch()
    await rig.session.pause()
    assertStayed(try await task.value, .cancelled)
    let after = await rig.epoch()
    XCTAssertEqual(epoch, after)
  }
  func testUnavailableOnLiveMMTAndDiscontinuousSources() async throws {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    let url = root.appendingPathComponent(".local/fixtures/bs4k-hlg.mmts")
    guard FileManager.default.fileExists(atPath: url.path) else {
      throw XCTSkip("MMT fixture missing")
    }
    let catalog = try await session.prepare(PlaybackSourceContext(.file(url)))
    XCTAssertEqual(catalog.capabilities.commercialSkip, .unsupported)
    do {
      _ = try await session.skipCommercial()
      XCTFail("MMT skip accepted")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .unsupported) }
    await session.stop()

    let live = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { FakeMediaWorker() })
    addTeardownBlock { await live.stop() }
    do {
      _ = try await live.skipCommercial()
      XCTFail("idle skip accepted")
    } catch let failure as PlaybackFailure { XCTAssertEqual(failure, .unsupported) }

    // A discontinuous timeline: the capability reports it and the skip refuses.
    XCTAssertEqual(
      PreparedSource.commercialSkipAvailability(
        finite: true, seekable: true,
        length: 1000, inner: KIRINO_INNER_TS, timelineDiscontinuous: true), .unavailable)
    XCTAssertEqual(
      PreparedSource.commercialSkipAvailability(
        finite: true, seekable: true,
        length: 1000, inner: KIRINO_INNER_TS, timelineDiscontinuous: false), .available)
    XCTAssertEqual(
      PreparedSource.commercialSkipAvailability(
        finite: false, seekable: true,
        length: nil, inner: KIRINO_INNER_TS, timelineDiscontinuous: false), .unavailable)
    XCTAssertEqual(
      PreparedSource.commercialSkipAvailability(
        finite: true, seekable: true,
        length: 1000, inner: KIRINO_INNER_MMT, timelineDiscontinuous: false), .unsupported)
  }

  private func walk(reason: KirinoCommercialWalkReason, end: Double? = nil)
    -> KirinoCommercialWalkResult
  {
    var result = KirinoCommercialWalkResult()
    result.reason = reason
    if let end {
      result.has_end = true
      result.end_us = Int64(end * 1e6)
    }
    return result
  }
  func testEconomicalWalkTriesAtMostTwoAnchors() {
    XCTAssertEqual(
      CommercialSkipWalk.anchors([3, 2, 1], effort: KIRINO_COMMERCIAL_SEARCH_ECONOMICAL), [3, 2])
    XCTAssertEqual(
      CommercialSkipWalk.anchors([3, 2, 1], effort: KIRINO_COMMERCIAL_SEARCH_THOROUGH), [3, 2, 1])
  }
  func testLandingTable() {
    let position = PlaybackTime(value: 100, timescale: 1, epoch: 0)
    func expect(
      _ reason: KirinoCommercialWalkReason, end: Double?, target: Double?,
      line: UInt = #line
    ) {
      let landing = CommercialSkipLanding.target(
        walk: walk(reason: reason, end: end), position: position)
      if let target {
        XCTAssertEqual(landing?.cmTime.seconds ?? 0, target, accuracy: 1e-6, line: line)
      } else {
        XCTAssertNil(landing, line: line)
      }
    }
    expect(KIRINO_WALK_GRID_ENDED, end: 160, target: 159)
    expect(KIRINO_WALK_BUDGET_EXHAUSTED, end: 160, target: 159)
    expect(KIRINO_WALK_READ_FAILED, end: 160, target: 159)
    expect(KIRINO_WALK_SOURCE_ENDED, end: 160, target: 159)
    expect(KIRINO_WALK_GRID_ENDED, end: nil, target: nil)
    expect(KIRINO_WALK_BUDGET_EXHAUSTED, end: nil, target: nil)
    expect(KIRINO_WALK_READ_FAILED, end: 90, target: nil)
    expect(KIRINO_WALK_SOURCE_ENDED, end: 90, target: nil)
    expect(KIRINO_WALK_SOURCE_CHANGED, end: 160, target: nil)
    expect(KIRINO_WALK_CANCELLED, end: 160, target: nil)
  }

  /// A silence that has ended: 400 ms quiet at `at`, then tone.
  private func feedSilence(_ detector: CommercialDetector, at: Int64) {
    func feed(silent: Bool, pts: Int64, duration: Int64) {
      let rate: Int32 = 48000
      let count = Int(duration * Int64(rate) / 1_000_000)
      let samples = [Float](repeating: silent ? 0 : 0.5, count: count)
      samples.withUnsafeBytes { raw in
        var plane = KirinoPlaneView(
          data: raw.bindMemory(to: UInt8.self).baseAddress, size: raw.count, stride: 0)
        withUnsafePointer(to: &plane) { planes in
          var view = KirinoFrameView()
          view.kind = KIRINO_MEDIA_AUDIO
          view.pts = KirinoTime(value: pts, timescale: 1_000_000, epoch: 0, valid: true)
          view.sample_rate = rate
          view.channels = 1
          view.sample_count = Int32(count)
          view.sample_format = KIRINO_SAMPLE_F32
          view.planes = planes
          view.plane_count = 1
          kirino_commercial_detector_feed_audio(detector.native, &view)
        }
      }
    }
    feed(silent: true, pts: at, duration: 400_000)
    feed(silent: false, pts: at + 400_000, duration: 100_000)
  }
}
