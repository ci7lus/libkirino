// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackFailureReportTests: XCTestCase, @unchecked Sendable {
  private struct Unexpected: Error, CustomStringConvertible { let description: String }
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/group3-images.ts")
  }
  @OutputActor private func session(
    limits: PlaybackLimits,
    worker: @escaping @Sendable () -> any MediaWorking
  ) -> PlaybackSession {
    let backend = FakeOutput()
    backend.autoComplete = true
    return PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: worker)
  }
  private func firstReport(_ stream: AsyncStream<PlaybackEvent>) -> Task<
    PlaybackFailureReport?, Never
  > {
    Task {
      for await event in stream { if case .failure(let report) = event { return report } }
      return nil
    }
  }
  private func packetBytes(_ report: PlaybackFailureReport) throws -> PlaybackBudgetExceeded {
    guard case .budget(let exceeded) = report.diagnostic.cause, exceeded.budget == .packetBytes
    else {
      throw Unexpected(description: "cause is not a packet budget: \(String(reflecting: report))")
    }
    return exceeded
  }

  /// Holds the audio the worker hands over, as a stalled audio output does, while
  /// video is consumed, so compressed audio accumulates in the worker.
  private func failedStep(limits: PlaybackLimits) async throws -> WorkerEvent {
    let worker = MediaWorker(limits: limits)
    defer { worker.cancel() }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))),
      purpose: .prepare, service: .automatic, generation: 1)
    let selections = worker.events.consumeSelectionResults()
    defer { selections.cancel() }
    let watchdog = Task {
      try await Task.sleep(for: .seconds(20))
      worker.cancel()
    }
    defer { watchdog.cancel() }
    var held: [OwnedMedia] = []
    for await event in worker.events {
      switch event {
      case .failed: return event
      case .ended: throw Unexpected(description: "worker ended after \(held.count) audio buffers")
      case .media(let media, _) where media.kind == .audio:
        held.append(media)
        worker.events.acknowledge()
      default: worker.events.acknowledgeUnstaged(event)
      }
    }
    throw Unexpected(description: "worker events finished after \(held.count) audio buffers")
  }

  @OutputActor func testFailedWorkerStepReportsItsPacketBudgetWorkerStateAndUsage() async throws {
    let bound = 128 * 1024
    let limits = PlaybackLimits(maxAudioPacketBytes: bound)
    let event = try await failedStep(limits: limits)
    guard case .failed(let failure, _, let diagnostic, let state) = event else { return XCTFail() }

    let fake = FakeMediaWorker()
    let session = session(limits: limits) { fake }
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let reported = firstReport(await session.events())
    _ = await session.receive(
      .failed(
        failure, generation: await session.generation,
        diagnostic: diagnostic, worker: state))
    let value = await reported.value
    let report = try XCTUnwrap(value)
    await session.stop()

    XCTAssertEqual(failure, .limit)
    XCTAssertEqual(report.diagnostic.origin, .workerStep)
    XCTAssertFalse(report.diagnostic.recoverable)
    let exceeded = try packetBytes(report)
    XCTAssertEqual(exceeded.kind, .audio)
    XCTAssertEqual(exceeded.limit, UInt64(bound))
    let used = try XCTUnwrap(exceeded.used)
    let requested = try XCTUnwrap(exceeded.requested)
    XCTAssertGreaterThan(used + requested, UInt64(bound))

    let worker = try XCTUnwrap(report.worker)
    XCTAssertGreaterThan(worker.inputBytes, 0)
    XCTAssertGreaterThan(worker.producedAudioBuffers, 0)
    XCTAssertGreaterThan(worker.producedVideoFrames, 0)
    XCTAssertEqual(UInt64(worker.audioPackets.bytes), used)
    XCTAssertGreaterThan(worker.audioPackets.count, 0)
    let packets = try XCTUnwrap(report.budgets.first { $0.budget == .packetBytes(.audio) })
    XCTAssertEqual(packets.limit, UInt64(bound))
    XCTAssertEqual(packets.used, used)
    XCTAssertEqual(packets.peak, UInt64(worker.audioPackets.peakBytes))
    let count = try XCTUnwrap(report.budgets.first { $0.budget == .packetCount(.audio) })
    XCTAssertEqual(count.limit, UInt64(limits.maxPacketCount))
    XCTAssertEqual(count.used, UInt64(worker.audioPackets.count))
    XCTAssertEqual(
      report.budgets.first { $0.budget == .packetBytes(.video) }?.limit,
      UInt64(limits.maxVideoPacketBytes))
    print("worker step failure report \(String(reflecting: report))")
  }

  @OutputActor func testPacketBudgetRefusedAtOpenNamesTheBudgetInTheSessionReport() async throws {
    let bound = 64
    let limits = PlaybackLimits(maxAudioPacketBytes: bound)
    let session = session(limits: limits) { MediaWorker(limits: limits) }
    let reported = firstReport(await session.events())
    do {
      _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
      XCTFail("a \(bound)-byte audio budget was admitted")
    } catch {}
    let value = await reported.value
    let report = try XCTUnwrap(value)
    await session.stop()

    XCTAssertEqual(report.diagnostic.origin, .workerOpen)
    let exceeded = try packetBytes(report)
    XCTAssertEqual(exceeded.kind, .audio)
    XCTAssertEqual(exceeded.limit, UInt64(bound))
    XCTAssertGreaterThan(try XCTUnwrap(exceeded.requested), UInt64(bound))
    XCTAssertNil(report.worker)
    XCTAssertNil(
      report.budgets.first { $0.budget == .packetBytes(.audio) },
      "packet use is reported only with the worker state it is read from")
  }

  @OutputActor private func failedLiveOpen(_ mode: HTTPFixtureServer.Mode) async throws
    -> PlaybackFailureReport
  {
    let server = try HTTPFixtureServer(mode, size: 16384)
    defer { server.stop() }
    let limits = PlaybackLimits()
    let session = session(limits: limits) { MediaWorker(limits: limits) }
    let reported = firstReport(await session.events())
    do {
      _ = try await session.prepare(
        PlaybackSourceContext(.http(.init(url: server.url, kind: .live))))
      XCTFail("the live input opened")
    } catch {}
    let value = await reported.value
    await session.stop()
    return try XCTUnwrap(value)
  }

  @OutputActor func testRefusedLiveOpenReportsTheHTTPStatus() async throws {
    let report = try await failedLiveOpen(.unauthorized)
    XCTAssertEqual(report.diagnostic.origin, .workerOpen)
    XCTAssertEqual(report.diagnostic.code, Int32(KIRINO_IO_ERROR.rawValue))
    XCTAssertEqual(report.diagnostic.context?.platformError, .httpStatus(code: 401))
  }

  func testRefusedRecordingSeekRangeReportsHTTPStatusDuringClassification() async throws {
    for cached in [false, true] {
      let server = try HTTPFixtureServer(.range, reopenMode: .originTimeout)
      defer { server.stop() }
      let source = try PreparedSource(
        PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))),
        buffering: cached
          ? .init(buffers: .init(pastBufferBytes: 1_048_576, futureBufferBytes: 65536)) : nil)
      let first = try await source.open(purpose: .prepare)
      first.driver.cancel()
      await first.driver.join()

      let worker = MediaWorker(limits: .init(maxRecoveryBytes: 65536))
      defer { worker.cancel() }
      worker.start(
        source: source, purpose: .recordingSeek, service: .automatic,
        generation: 2, seek: .byteOffset(131072))
      var diagnostic: PlaybackDiagnostic?
      for await event in worker.events {
        if case .failed(_, _, let value, _) = event {
          diagnostic = value
          break
        }
        worker.events.acknowledgeUnstaged(event)
      }
      XCTAssertTrue(server.requests.contains { $0.lowercased().contains("range: bytes=98304-") })
      XCTAssertEqual(diagnostic?.code, Int32(KIRINO_IO_ERROR.rawValue))
      XCTAssertEqual(diagnostic?.context?.openPhase, .inputClassification)
      XCTAssertEqual(diagnostic?.context?.platformError, .httpStatus(code: 522), "cached=\(cached)")
    }
  }

  @OutputActor func testUnreachableLiveOpenReportsTheURLError() async throws {
    let report = try await failedLiveOpen(.disconnectBeforeHeaders)
    XCTAssertEqual(report.diagnostic.origin, .workerOpen)
    XCTAssertEqual(report.diagnostic.code, Int32(KIRINO_IO_ERROR.rawValue))
    guard case .nsError(let domain, _) = report.diagnostic.context?.platformError else {
      return XCTFail("no URL error: \(String(reflecting: report.diagnostic))")
    }
    XCTAssertEqual(domain, NSURLErrorDomain)
  }

  @OutputActor func testInputOpenFailureKeepsItsOriginalStatus() async throws {
    for error in [InputFailure.noMemory, .invalidRequest, .notOpen, .resourceLimit] {
      let limits = PlaybackLimits()
      let session = session(limits: limits) { MediaWorker(limits: limits) }
      let reported = firstReport(await session.events())
      do {
        _ = try await session.prepare(
          PlaybackSourceContext(
            .http(
              .init(
                url: URL(string: "http://127.0.0.1:1/live")!, kind: .live,
                headers: { throw error }))))
        XCTFail("the rejected headers opened")
      } catch {}
      let value = await reported.value
      let report = try XCTUnwrap(value)
      await session.stop()
      XCTAssertEqual(report.diagnostic.code, Int32(error.status.rawValue), "\(error)")
      XCTAssertEqual(report.diagnostic.context?.inputFailure, error)
      XCTAssertEqual(report.diagnostic.context?.openPhase, .inputOpen)
    }
  }

  func testNativeAnalysisRefusalKeepsTheSetupPhaseAndNativeStatus() throws {
    let identity = try SourceIdentity()
    XCTAssertThrowsError(
      try NativeAnalysis(
        identity: identity, transport: .mmt,
        service: .ts(serviceID: 1))
    ) { error in
      guard let failure = error as? MediaOpenFailure else { return XCTFail("\(error)") }
      XCTAssertEqual(failure.phase, .analysisCreate)
      XCTAssertEqual(failure.nativeStatus, KIRINO_UNSUPPORTED)
    }
  }

  @OutputActor func testHeaderProviderFailureKeepsItsDomainAndCode() async throws {
    let limits = PlaybackLimits()
    let session = session(limits: limits) { MediaWorker(limits: limits) }
    let reported = firstReport(await session.events())
    do {
      _ = try await session.prepare(
        PlaybackSourceContext(
          .http(
            .init(
              url: URL(string: "http://127.0.0.1:1/live")!, kind: .live,
              headers: {
                throw NSError(
                  domain: "HeaderProvider", code: 42,
                  userInfo: [NSLocalizedDescriptionKey: "private description"])
              }))))
      XCTFail("the rejected headers opened")
    } catch {}
    let value = await reported.value
    let report = try XCTUnwrap(value)
    await session.stop()
    XCTAssertEqual(
      report.diagnostic.context?.platformError, .nsError(domain: "HeaderProvider", code: 42))
    XCTAssertFalse(String(reflecting: report).contains("private description"))
  }

  @OutputActor func testSessionBudgetsCarryTheirLimits() async throws {
    let limits = PlaybackLimits(maxRetainedOutputFrames: 64)
    let fake = FakeMediaWorker()
    let session = session(limits: limits) { fake }
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let reported = firstReport(await session.events())
    _ = await session.receive(.failed(.failed(code: 8), generation: await session.generation))
    let value = await reported.value
    let report = try XCTUnwrap(value)
    await session.stop()

    let expected: [PlaybackBudgetUsage.Budget: Int] = [
      .stagedBytes(.audio): limits.pendingBytesPerKind,
      .stagedCount(.audio): limits.pendingCount(.audio),
      .stagedBytes(.video): limits.pendingBytesPerKind,
      .stagedCount(.video): limits.pendingCount(.video),
      .retainedBytes(.video): limits.maxRetainedOutputBytes, .retainedFrames(.video): 64,
      .retainedBytes(.audio): limits.maxRetainedOutputBytes, .retainedFrames(.audio): 64,
      .sharedVideoBytes: limits.maxVideoBytes,
    ]
    for (budget, limit) in expected {
      XCTAssertEqual(
        report.budgets.first { $0.budget == budget }?.limit, UInt64(limit), "\(budget)")
    }
    XCTAssertNil(report.worker)
    XCTAssertFalse(
      report.budgets.contains { if case .packetBytes = $0.budget { true } else { false } })
  }
}
