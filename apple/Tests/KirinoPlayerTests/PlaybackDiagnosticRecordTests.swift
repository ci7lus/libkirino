// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackDiagnosticRecordTests: XCTestCase, @unchecked Sendable {
  func testDifferentOpeningPhasesDoNotHideEachOther() {
    var log = PlaybackDiagnosticLog()
    for (index, phase) in [PlaybackOpenPhase.inputOpen, .analysisCreate].enumerated() {
      log.record(
        .init(
          code: 6, recoverable: false, origin: .workerOpen,
          context: .init(generation: 3, inputFailure: .ioError, openPhase: phase)),
        at: UInt64(index), position: nil)
    }
    XCTAssertEqual(log.ordered.count, 2)
    XCTAssertEqual(
      log.ordered.map { $0.diagnostic.context?.openPhase }, [.inputOpen, .analysisCreate])
  }

  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/group3-images.ts")
  }
  private let invalidData = PlaybackDiagnostic(
    code: Int32(KIRINO_INVALID_DATA.rawValue), recoverable: true, cause: .invalidData,
    origin: .workerStep)
  private let overflow = PlaybackDiagnostic(
    code: Int32(KIRINO_LIMIT.rawValue), recoverable: true, cause: .videoOverflow,
    origin: .workerStep)

  /// Sends `diagnostics` to a prepared session, fails it, and returns the report and
  /// the observation after the failure.
  @OutputActor private func fail(after diagnostics: [PlaybackDiagnostic]) async throws
    -> (PlaybackFailureReport, PlaybackObservation)
  {
    let backend = FakeOutput()
    backend.autoComplete = true
    let fake = FakeMediaWorker()
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { fake })
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let stream = await session.events()
    let reported = Task { () -> PlaybackFailureReport? in
      for await event in stream { if case .failure(let report) = event { return report } }
      return nil
    }
    let generation = await session.generation
    for diagnostic in diagnostics {
      _ = await session.receive(.diagnostic(diagnostic, generation: generation))
    }
    _ = await session.receive(.failed(.failed(code: 8), generation: generation))
    let value = await reported.value
    let observation = await session.observation()
    await session.stop()
    return (try XCTUnwrap(value), observation)
  }

  @OutputActor func testBurstOfEqualDiagnosticsOccupiesOneEntry() async throws {
    let (report, observation) = try await fail(after: Array(repeating: invalidData, count: 500))

    XCTAssertEqual(report.recent.count, 2)
    XCTAssertEqual(report.recent[0].diagnostic, invalidData)
    XCTAssertEqual(report.recent[0].repeats, 499)
    XCTAssertLessThanOrEqual(report.recent[0].firstAt, report.recent[0].lastAt)
    XCTAssertEqual(report.recent[1].diagnostic, report.diagnostic)
    XCTAssertEqual(report.recent[1].repeats, 0)
    XCTAssertLessThanOrEqual(report.recent[0].lastAt, report.recent[1].firstAt)
    XCTAssertEqual(observation.diagnostics, 501, "coalesced diagnostics still count in the totals")
    XCTAssertEqual(observation.limitsReached, 0)
  }

  @OutputActor func testDifferentDiagnosticAfterABurstIsKept() async throws {
    let sent =
      Array(repeating: invalidData, count: 3) + [overflow] + Array(repeating: invalidData, count: 2)
    let (report, observation) = try await fail(after: sent)

    XCTAssertEqual(
      report.recent.map(\.diagnostic), [invalidData, overflow, invalidData, report.diagnostic])
    XCTAssertEqual(report.recent.map(\.repeats), [2, 0, 1, 0])
    XCTAssertEqual(observation.diagnostics, 7)
    XCTAssertEqual(observation.limitsReached, 1)
  }

  @OutputActor func testOldestEntriesAreEvictedBeyondSixteen() async throws {
    let sent = (0..<20).map { index in
      PlaybackDiagnostic(code: Int32(100 + index), recoverable: true, origin: .workerStep)
    }
    let (report, observation) = try await fail(after: sent)

    XCTAssertEqual(report.recent.count, 16)
    XCTAssertEqual(report.recent.dropLast().map(\.diagnostic.code), (105..<120).map(Int32.init))
    XCTAssertEqual(report.recent.last?.diagnostic, report.diagnostic)
    XCTAssertEqual(report.recent.map(\.firstAt), report.recent.map(\.firstAt).sorted())
    XCTAssertEqual(observation.diagnostics, 21)
  }
}
