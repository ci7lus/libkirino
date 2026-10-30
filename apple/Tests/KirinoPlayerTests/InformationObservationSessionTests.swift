import CoreMedia
import CoreVideo
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class InformationObservationSessionTests: XCTestCase, @unchecked Sendable {
  @OutputActor func testInputReportBeforeAcquisitionRequiresCurrentSourceAndGeneration()
    async throws
  {
    let worker = FakeMediaWorker(kinds: [.audio], sourceScopedIdentities: true)
    let session = PlaybackSession(output: Self.output(), workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let generation = await session.generation
    for invalid in [1, 2, 0] {
      var format = KirinoInputInfo()
      format.source.value = invalid == 1 ? catalog.sourceID.value + 1 : catalog.sourceID.value
      format.outer = KIRINO_OUTER_TLV
      format.state = KIRINO_INPUT_IDENTIFIED
      worker.information?.publish(
        .init(
          generation: invalid == 2 ? generation - 1 : generation,
          summary: .init(), format: InputFormatInformation(format),
          time: RecordingTimeInformation(.init()), si: nil, clock: nil))
      let input = await session.inputInformation()
      if invalid != 0 {
        XCTAssertNil(input.format)
      } else {
        XCTAssertEqual(input.format?.sourceID, catalog.sourceID)
        XCTAssertEqual(input.format?.outer, .tlv)
        XCTAssertNil(input.stamp.observation)
      }
    }
    await session.stop()
  }
  @OutputActor private static func output() -> AppleOutput {
    let backend = FakeOutput()
    backend.autoComplete = true
    return AppleOutput(backend: backend)
  }
  @OutputActor func testProgressOnlyDoesNotMaterializeMetadata() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: Self.output(), workerFactory: { worker })
    let observation = try await session.observeInformation([.progress])
    var iterator = observation.makeAsyncIterator()
    let initial = try await iterator.next()
    XCTAssertEqual(initial?.values.map(\.interest), [.progress])
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let prepared = try await iterator.next()
    XCTAssertNotEqual(initial?.scope, prepared?.scope)
    let stats = await session.informationWorkStatistics
    XCTAssertEqual(stats.serviceMaterializations, 0)
    XCTAssertEqual(stats.programProjections, 0)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testAcquisitionOnlyUsesSummary() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let session = PlaybackSession(output: Self.output(), workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    let observation = try await session.observeInformation([.acquisitionDetails])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    var q = KirinoAcquisitionSummary()
    q.observation = KirinoObservationID(
      source: KirinoSourceID(value: catalog.sourceID.value),
      acquisition_epoch: max(1, catalog.observation.acquisitionEpoch))
    q.services.state = KIRINO_ACQUISITION_AVAILABLE
    q.state_revision = 1
    let generation = await session.generation
    worker.information?.publish(
      .init(
        generation: generation, summary: q,
        format: InputFormatInformation(.init()), time: RecordingTimeInformation(.init()), si: nil,
        clock: nil))
    try await Task.sleep(for: .milliseconds(100))
    let changed = try await iterator.next()
    guard case .acquisitionDetails(let value) = changed?.values.first else {
      return XCTFail("no state")
    }
    XCTAssertEqual(value.services.state, .available)
    let stats = await session.informationWorkStatistics
    XCTAssertEqual(stats.serviceMaterializations, 0)
    XCTAssertEqual(stats.programProjections, 0)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testColdBaselineStopAndOldProjection() async throws {
    let worker = FakeMediaWorker(kinds: [.audio], startDelay: 0.05)
    let session = PlaybackSession(output: Self.output(), workerFactory: { worker })
    let observation = try await session.observeInformation([.input, .services, .presentedProgram])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    let preparing = Task {
      try? await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/unused.ts"))))
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while await session.state != .preparing, ContinuousClock.now < deadline { await Task.yield() }
    let preparingState = await session.state
    XCTAssertEqual(preparingState, .preparing)
    await session.stop()
    _ = await preparing.value
    let stopped = try await iterator.next()
    XCTAssertNil(stopped?.scope.sourceID)
    XCTAssertEqual(stopped?.values.count, 3)
    await observation.cancel()
  }
  @OutputActor func testFrozenProvenanceAndOutputPairing() async throws {
    let output = Self.output()
    let session = PlaybackSession(
      output: output,
      workerFactory: { FakeMediaWorker(kinds: [.video], finite: false, seekable: false) })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    let generation = await session.generation
    let frame = try FrozenPresentationTests.frame(value: 40, pts: 1)
    CVBufferSetAttachment(
      CMSampleBufferGetImageBuffer(frame.sample)!,
      "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: generation)] as CFDictionary, .shouldPropagate)
    let media = OwnedMedia(
      sample: frame.sample, kind: .video, trackID: .fixture(100),
      nativeEpoch: frame.nativeEpoch, formatID: frame.formatID, bytes: frame.bytes)
    _ = await session.receive(.media(media, generation: generation))
    try await session.play()
    (output.backend as! FakeOutput).displayedSample = media.sample
    await MainActor.run {}
    await session.pause()
    let frozen = await session.presentationInformation()
    XCTAssertTrue(frozen.frozen)
    let observation = try await session.observeInformation([
      .presentedProgram, .caption(.normal), .caption(.pictureInPicture),
    ])
    var iterator = observation.makeAsyncIterator()
    let initial = try await iterator.next()
    XCTAssertEqual(
      Set(initial?.values.map(\.interest) ?? []),
      [.presentedProgram, .caption(.normal), .caption(.pictureInPicture)])
    for item in initial?.values ?? [] {
      if case .caption(let output, let value) = item {
        XCTAssertEqual(output, value.output)
        if output == .normal {
          XCTAssertTrue(value.frozen)
          XCTAssertEqual(value.provenance, frozen.identity.map(InformationProvenance.init))
        }
      }
      if case .presentedProgram(let value) = item {
        XCTAssertTrue(value.frozen)
        XCTAssertEqual(value.provenance, frozen.identity.map(InformationProvenance.init))
      }
    }
    let stats = await session.informationWorkStatistics
    XCTAssertEqual(stats.programProjections, 0)
    await observation.cancel()
    await session.stop()
  }
  @OutputActor func testSubscriberLimitRecovery() async throws {
    let session = PlaybackSession(
      output: Self.output(),
      workerFactory: { FakeMediaWorker(kinds: [.audio]) })
    var held: [InformationObservation] = []
    for _ in 0..<8 { held.append(try await session.observeInformation([.input])) }
    do {
      _ = try await session.observeInformation([.input])
      XCTFail("overflow accepted")
    } catch { XCTAssertEqual(error as? InformationObservationFailure, .subscriberLimit) }
    await held.removeLast().cancel()
    let replacement = try await session.observeInformation([.input])
    await replacement.cancel()
    for value in held { await value.cancel() }
    await session.stop()
  }
  func testInvalidationsCanBeReattachedAfterCancellation() async throws {
    let hub = InformationInvalidations()
    let stream = hub.changes
    let waiting = Task {
      var iterator = stream.makeAsyncIterator()
      return await iterator.next()
    }
    waiting.cancel()
    _ = await waiting.value
    var next = hub.changes.makeAsyncIterator()
    hub.signal()
    let update = await next.next()
    XCTAssertNotNil(update)
  }
  func testLimitRecoveryWithoutPumpRetry() async throws {
    var config = KirinoAnalysisConfig()
    config.mode = KIRINO_ANALYSIS_CONTINUOUS
    var analysis: OpaquePointer?
    XCTAssertEqual(kirino_analysis_create(&config, &analysis), KIRINO_OK)
    let a = try XCTUnwrap(analysis)
    defer { kirino_analysis_destroy(a) }
    var fixture = InformationFixture()
    fixture.headers()
    fixture.events()
    XCTAssertEqual(fixture.feed(a, offset: 0), KIRINO_OK)
    var q = KirinoAcquisitionSummary()
    XCTAssertEqual(kirino_analysis_query(a, &q), KIRINO_OK)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(a, 0, &snapshot), KIRINO_OK)
    let si = NativeSIInformation(adopting: try XCTUnwrap(snapshot))
    let publication = NativeInformationPublication(
      generation: 1, summary: q,
      format: InputFormatInformation(.init()), time: RecordingTimeInformation(.init()), si: si,
      clock: nil)
    let executor = InformationExecutor()
    var held: ServiceInformationSnapshot? = await executor.services(publication)
    XCTAssertFalse(held!.programs.isEmpty)
    await executor.reset()
    var leases: [OpaquePointer] = []
    while true {
      var lease: OpaquePointer?
      if kirino_si_reserve_copied_bytes(si.handle, 1024, &lease) != KIRINO_OK { break }
      leases.append(try XCTUnwrap(lease))
    }
    let limited = await executor.serviceContent(publication)
    XCTAssertEqual(limited.state, .limited)
    var changes = executor.invalidations.changes.makeAsyncIterator()
    for lease in leases { kirino_information_bytes_release(lease) }
    held = nil
    _ = await changes.next()
    let recovered = await executor.serviceContent(publication)
    XCTAssertFalse(recovered.programs.isEmpty)
    XCTAssertNotEqual(recovered.state, .limited)
  }
  @OutputActor func testSessionCanDeallocateWithSuspendedReader() async throws {
    var session: PlaybackSession? = PlaybackSession(
      output: Self.output(),
      workerFactory: { FakeMediaWorker(kinds: [.audio]) })
    weak var weakSession = session
    let observation = try await session!.observeInformation([.input])
    var iterator = observation.makeAsyncIterator()
    _ = try await iterator.next()
    let waiting = Task { try await iterator.next() }
    try await Task.sleep(for: .milliseconds(10))
    session = nil
    for _ in 0..<100 where weakSession != nil { try await Task.sleep(for: .milliseconds(1)) }
    XCTAssertNil(weakSession)
    waiting.cancel()
    _ = try await waiting.value
  }
}
