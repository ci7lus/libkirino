// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class AnalysisRunnerTests: XCTestCase, @unchecked Sendable {
  private let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
  func testCancellationBeforeWitnessReadCannotInstallAnUnobservedBaseline() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let context = try PlaybackSourceContext(.file(url))
    let owner = try context.makeIdentity()
    let entered = expectation(description: "opening reached witness read")
    let cancelled = expectation(description: "file cancelled before witness read")
    let driver = CancellationWitnessInput(
      FileInput(url: url), entered: entered, cancelled: cancelled)
    defer { driver.releaseWitness() }
    let analysis = Task {
      try await AnalysisRunner.run(
        driver: driver, request: .init(information: .input),
        sourceContext: context, identity: owner)
    }
    await fulfillment(of: [entered], timeout: 2)
    analysis.cancel()
    await fulfillment(of: [cancelled], timeout: 2)
    driver.releaseWitness()
    let result = try await analysis.value
    XCTAssertEqual(result.termination, .cancelled)
    XCTAssertNil(context.witness)
    try Data([4, 5, 6]).write(to: url)
    let first = try await PreparedSource(context).open(purpose: .prepare)
    first.driver.cancel()
    guard case .file? = context.witness else {
      return XCTFail("First accepted witness was not retained")
    }
    try Data([7, 8, 9]).write(to: url)
    try FileManager.default.setAttributes(
      [.modificationDate: Date(timeIntervalSinceNow: 2)], ofItemAtPath: url.path)
    do {
      let changed = try await PreparedSource(context).open(purpose: .prepare)
      changed.driver.cancel()
      XCTFail("Replacement bypassed the first accepted witness")
    } catch { XCTAssertEqual(error as? InputFailure, .sourceChanged) }
  }
  func testContextCarriesCanonicalServiceIntoNativePlaybackCatalog() async throws {
    let source = try PlaybackSourceContext(
      .file(root.appendingPathComponent(".local/fixtures/mpeg2-mono.ts")))
    let analysis = try await AnalysisRunner.run(
      source: source,
      request: .init(information: [.input, .inventory, .components]))
    let inventory = await analysis.serviceInformation()
    let selected = try XCTUnwrap(inventory.services.compactMap(\.id).first)
    let received = expectation(description: "native catalog selected the analyzed service")
    let worker = MediaWorker()
    let delivery = Task { () -> PlaybackCatalog? in
      for await event in worker.events {
        switch event {
        case .catalog(let catalog, _):
          received.fulfill()
          return catalog
        case .failed(let failure, _, _, _):
          XCTFail("native preparation failed: \(failure)")
          received.fulfill()
          return nil
        default: break
        }
      }
      return nil
    }
    let prepared = try PreparedSource(source, service: .canonical(selected))
    worker.start(source: prepared, purpose: .prepare, service: .canonical(selected), generation: 1)
    await fulfillment(of: [received], timeout: 10)
    worker.cancel()
    await worker.join()
    delivery.cancel()
    let published = await delivery.value
    let catalog = try XCTUnwrap(published)
    XCTAssertEqual(catalog.serviceID, selected)
    XCTAssertEqual(catalog.sourceID, analysis.format.sourceID)
    XCTAssertGreaterThan(
      catalog.observation.acquisitionEpoch, try XCTUnwrap(analysis.observation).acquisitionEpoch)
  }
  func testContextReacquiresCanonicalMMTServiceWithoutRetainingItsProducer() async throws {
    let descriptor = PlaybackSource.file(
      root.appendingPathComponent(".local/fixtures/mmt-information.mmts"))
    let source = try PlaybackSourceContext(descriptor)
    let first = try await AnalysisRunner.run(
      source: source,
      request: .init(information: [.input, .inventory, .components]))
    let inventory = await first.serviceInformation()
    let selected = try XCTUnwrap(inventory.services.compactMap(\.id).first)
    XCTAssertGreaterThan(selected.value, UInt64(UInt32.max))
    var retained = [first]
    var epoch = try XCTUnwrap(first.observation).acquisitionEpoch
    for _ in 0..<20 {
      let next = try await AnalysisRunner.run(
        source: source,
        request: .init(
          information: [.input, .inventory, .components], service: .canonical(selected)))
      XCTAssertEqual(next.termination, .satisfied)
      XCTAssertEqual(next.format.sourceID, selected.sourceID)
      XCTAssertEqual(next.selection.selectedService, selected)
      XCTAssertEqual(next.selection.acquisition.state, .available)
      XCTAssertGreaterThan(try XCTUnwrap(next.observation).acquisitionEpoch, epoch)
      epoch = try XCTUnwrap(next.observation).acquisitionEpoch
      retained.append(next)
    }
    XCTAssertEqual(retained.count, 21)
    let different = try PlaybackSourceContext(descriptor)
    let refused = try await AnalysisRunner.run(
      source: different,
      request: .init(information: .input, service: .canonical(selected)))
    XCTAssertEqual(refused.termination, .sourceChanged)
  }
  func testMMTRecordingReportsTracksHeadersAndDurationWithoutDecoding() async throws {
    for (name, width, height) in [
      ("bs4k-sdr.mmts", 3840, 2160), ("bs8k-multichannel.mmts", 7680, 4320),
    ] {
      let url = root.appendingPathComponent(".local/fixtures/\(name)")
      try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "\(name) missing")
      let result = try await AnalysisRunner.run(
        source: PlaybackSourceContext(.file(url)),
        request: .init(information: [.tracks, .codecHeaders, .duration], deadline: .seconds(30)))
      XCTAssertEqual(result.termination, .satisfied, name)
      let tracks = (await result.trackInformation()).tracks
      let video = try XCTUnwrap(tracks.first { $0.kind == .video }, name)
      XCTAssertEqual(video.video?.width, Int32(width), name)
      XCTAssertEqual(video.video?.height, Int32(height), name)
      XCTAssertEqual(video.decode.state, .available, name)
      XCTAssertTrue(tracks.contains { $0.kind == .audio }, name)
      XCTAssertEqual(result.transportCapabilities.decode.state, .available, name)
      let duration = try XCTUnwrap(result.recordingTime?.duration, name)
      XCTAssertTrue(duration.valid, name)
      XCTAssertGreaterThan(duration.cmTime.seconds, 1, name)
    }
  }
  func testMMTEvidenceComesFromTheActualInformationParserWithoutAMediaOrigin() async throws {
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/fixtures/mmt-information.mmts"))),
      request: .init(information: [.input, .services, .events]))
    let evidence = await result.mmtEvidence()
    XCTAssertEqual(
      result.format.observedProfiles, UInt32(KIRINO_IDENTIFY_TLV | KIRINO_IDENTIFY_MMTP_V0_HCFB))
    XCTAssertEqual(result.transportCapabilities.identify.state, .available)
    XCTAssertEqual(result.transportCapabilities.analyze.state, .available)
    XCTAssertEqual(result.transportCapabilities.decode.state, .pending)
    XCTAssertEqual(result.transportCapabilities.decode.reasons, .header)
    XCTAssertEqual(result.transportCapabilities.display.state, .pending)
    XCTAssertEqual(result.transportCapabilities.save.state, .pending)
    XCTAssertEqual(result.transportCapabilities.save.reasons, .bootstrap)
    XCTAssertEqual(evidence.mpt.state, .available)
    XCTAssertEqual(evidence.routes.state, .available)
    XCTAssertEqual(evidence.mptObservations.count, 1)
    XCTAssertEqual(evidence.flowBindings.count, 1)
    let mpt = try XCTUnwrap(evidence.mptObservations.first)
    XCTAssertEqual(mpt.routeGeneration, 1)
    XCTAssertEqual(mpt.assets[0].declaredTimescale, 180000)
    XCTAssertEqual(mpt.assets[0].timestamps[0].presentationNTP, 100 << 32)
    XCTAssertEqual(mpt.assets[0].extendedTimestamps[0].ptsOffsets[0].ticks, 3000)
    XCTAssertNil(mpt.assets[2].declaredTimescale)
  }
  func testMMTRunnerCopiesTypedInformationAlongsideUnsupportedRawRequest() async throws {
    var retained: ServiceInformationSnapshot?
    do {
      let result = try await AnalysisRunner.run(
        source: PlaybackSourceContext(
          .file(root.appendingPathComponent(".local/fixtures/mmt-information.mmts"))),
        request: .init(information: [.input, .services, .events, .broadcastTime, .rawSI]))
      XCTAssertEqual(result.format.inner, .mmt)
      XCTAssertEqual(result.termination, .unsupported)
      XCTAssertTrue(result.unsupported.contains(.rawSI))
      XCTAssertFalse(result.unsupported.contains(.services))
      XCTAssertFalse(result.unsupported.contains(.events))
      retained = await result.serviceInformation()
    }
    let copied = try XCTUnwrap(retained)
    XCTAssertEqual(copied.state, .available)
    XCTAssertEqual(copied.programState, .available)
    XCTAssertEqual(copied.programs.count, 1)
    let program = try XCTUnwrap(copied.programs.first)
    guard case .mmt(let details) = program.details else {
      return XCTFail("Expected MMT event details")
    }
    XCTAssertEqual(details.title.utf8, "録画された番組")
    XCTAssertEqual(details.title.encoding, .utf8)
    XCTAssertEqual(program.association, .unresolved)
    XCTAssertTrue(
      copied.services.contains { service in
        guard case .mmt? = service.transport else { return false }
        return service.components.count == 3
      })
    XCTAssertTrue(copied.services.flatMap(\.components).contains { $0.componentTag == 0 })
  }
  func testStaleTerminationIsDistinctFromSourceChange() {
    XCTAssertEqual(AnalysisTermination(KIRINO_RUN_STALE), .stale)
    XCTAssertEqual(AnalysisTermination(KIRINO_RUN_SOURCE_CHANGED), .sourceChanged)
    XCTAssertNotEqual(AnalysisTermination(KIRINO_RUN_STALE), .sourceChanged)
  }
  func testDataEventsWithoutComponentsUsesAnalysisFactory() async throws {
    let request = AnalysisRequest(information: [.dataEvents])
    XCTAssertEqual(request.native(milliseconds: 1000).information, UInt32(KIRINO_INFO_DATA_EVENTS))
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/acceptance/steady.ts"))), request: request)
    inputAssertEqual(result.termination, .satisfied)
    inputAssertEqual(result.trackCount, 0)
  }
  func testRawRequestUsesAnalysisFactory() async throws {
    let request = AnalysisRequest(information: [.rawSI], rawPIDs: [0], maxRawSections: 1)
    let native = request.native(milliseconds: 1000)
    XCTAssertEqual(native.information, UInt32(KIRINO_INFO_RAW_SI))
    XCTAssertEqual(native.raw_request.max_sections, 1)
    XCTAssertEqual(native.raw_request.max_bytes, 256 * 1024)
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/acceptance/steady.ts"))),
      request: request)
    inputAssertEqual(result.termination, .satisfied)
    inputAssertEqual(result.trackCount, 0)
    inputAssertEqual(result.serviceCount, 0)
    inputAssertEqual(result.format.outer, .ts188)
  }
  func testOmittedMediaViewsReportLimited() async throws {
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))),
      request: AnalysisRequest(information: [.tracks], maxSnapshots: 1))
    XCTAssertTrue(result.omitted.contains(.tracks))
    let tracks = await result.trackInformation()
    XCTAssertTrue(tracks.tracks.isEmpty)
    XCTAssertEqual(tracks.state, .limited)
  }
  func testIndependentFileHeaderAndDurationRequests() async throws {
    let headers = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))),
      request: AnalysisRequest(information: [.tracks, .codecHeaders]))
    inputAssertEqual(headers.termination, .satisfied)
    inputAssertEqual(headers.format.outer, .ts188)
    inputAssertEqual(headers.trackCount, 2)
    let tracks = await headers.trackInformation()
    inputAssertEqual(tracks.tracks.count, 2)
    XCTAssertTrue(tracks.tracks.contains { $0.codec == .h264 && $0.video?.width != nil })
    XCTAssertNotNil(headers.observation)
    let duration = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/acceptance/steady.ts"))),
      request: AnalysisRequest(information: [.duration]))
    inputAssertEqual(duration.termination, .satisfied)
    inputAssertEqual(duration.recordingTime?.confidence, .confirmed)
    XCTAssertNotNil(duration.recordingTime?.duration)
  }
  func testHTTPHeaderDeadlineAndMissingFileReturnReasonedResults() async throws {
    let began = ContinuousClock.now
    let request = HTTPRequest(
      url: URL(string: "http://127.0.0.1:1/analysis")!, kind: .live,
      headers: {
        try await Task.sleep(for: .seconds(3))
        return [:]
      })
    let result = try await AnalysisRunner.run(
      source: PlaybackSourceContext(.http(request)),
      request: .init(information: [.services], deadline: .milliseconds(40)))
    inputAssertEqual(result.termination, .deadline)
    XCTAssertLessThan(began.duration(to: .now), .seconds(1))
    let missing = try await AnalysisRunner.run(
      source: PlaybackSourceContext(
        .file(root.appendingPathComponent(".local/no-analysis-source.ts"))),
      request: .init(information: [.events]))
    inputAssertEqual(missing.termination, .ioFailure)
    inputAssertEqual(missing.eventCount, 0)
  }
  private final class SlowOpen: InputDriver, @unchecked Sendable {
    let lock = NSLock()
    var cancelled = false
    var capabilities: InputCapabilities { .init(finite: false, seekable: false, length: nil) }
    func open() async throws -> InputCapabilities {
      try await Task.sleep(for: .seconds(3))
      return capabilities
    }
    func read(_ maximum: Int) -> InputRead { .failure(.ioError) }
    func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
      .init(status: KIRINO_UNSUPPORTED, actual_offset: -1)
    }
    func cancel() { lock.withLock { cancelled = true } }
  }
  func testDeadlineIncludesOpenAndJoinsIt() async throws {
    let driver = SlowOpen()
    let started = ContinuousClock.now
    let result = try await AnalysisRunner.run(
      driver: driver, request: .init(information: [.services], deadline: .milliseconds(25)))
    inputAssertEqual(result.termination, .deadline)
    inputAssertEqual(result.format.state, .unobserved)
    XCTAssertLessThan(started.duration(to: .now), .seconds(1))
    XCTAssertTrue(driver.lock.withLock { driver.cancelled })
  }
  private final class StreamingInput: InputDriver, @unchecked Sendable {
    let buffer = InputBuffer(capacity: 16384)
    var capabilities: InputCapabilities { .init(finite: false, seekable: false, length: nil) }
    func open() async throws -> InputCapabilities { capabilities }
    func read(_ maximum: Int) -> InputRead { buffer.read(maximum) }
    func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
      .init(status: KIRINO_UNSUPPORTED, actual_offset: -1)
    }
    func cancel() { buffer.cancel() }
  }
  func testBlockedNativeDeadlineReturnsOwnedPartialResultAfterJoin() async throws {
    let driver = StreamingInput()
    let prefix = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts")
    ).prefix(8192)
    let appended = await driver.buffer.append(Data(prefix))
    XCTAssertTrue(appended)
    let result = try await AnalysisRunner.run(
      driver: driver, request: .init(information: [.events], deadline: .milliseconds(100)))
    inputAssertEqual(result.termination, .deadline)
    XCTAssertGreaterThan(result.serviceCount, 0)
    inputAssertEqual(driver.buffer.waitingReaders, 0)
    inputAssertEqual(result.format.outer, .ts188)
  }
  func testCancelUnblocksNativeReadBeforeReturningPartialResult() async throws {
    let driver = StreamingInput()
    let prefix = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts")
    ).prefix(8192)
    let appended = await driver.buffer.append(Data(prefix))
    XCTAssertTrue(appended)
    let task = Task {
      try await AnalysisRunner.run(driver: driver, request: .init(information: [.events]))
    }
    for _ in 0..<1000 where driver.buffer.waitingReaders == 0 {
      try await Task.sleep(for: .milliseconds(1))
    }
    XCTAssertGreaterThan(driver.buffer.waitingReaders, 0)
    task.cancel()
    let result = try await task.value
    inputAssertEqual(result.termination, .cancelled)
    inputAssertEqual(driver.buffer.waitingReaders, 0)
    XCTAssertGreaterThan(result.serviceCount, 0)
  }
}

private final class CancellationWitnessInput: InputDriver, @unchecked Sendable {
  private let base: any InputDriver
  private let entered, cancelled: XCTestExpectation
  private let gate = DispatchSemaphore(value: 0)
  private let lock = NSLock()
  private var notified = false
  init(_ base: any InputDriver, entered: XCTestExpectation, cancelled: XCTestExpectation) {
    self.base = base
    self.entered = entered
    self.cancelled = cancelled
  }
  var capabilities: InputCapabilities { base.capabilities }
  var identityWitness: InputWitness {
    entered.fulfill()
    XCTAssertEqual(gate.wait(timeout: .now() + 5), .success)
    return base.identityWitness
  }
  func releaseWitness() { gate.signal() }
  func open() async throws -> InputCapabilities { try await base.open() }
  func read(_ maximum: Int) -> InputRead { base.read(maximum) }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    base.seek(offset, whence: whence)
  }
  func cancel() {
    base.cancel()
    if lock.withLock({
      if notified { return false }
      notified = true
      return true
    }) {
      cancelled.fulfill()
    }
  }
  func interrupt() { base.interrupt() }
  func join() async { await base.join() }
}
