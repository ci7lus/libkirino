// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackDiagnosticCauseTests: XCTestCase, @unchecked Sendable {
  private func stepDetail(_ status: KirinoStatus, limit: KirinoAppleLimitDetail = .init())
    -> KirinoAppleFailureDetail
  {
    var detail = KirinoAppleFailureDetail()
    detail.operation = KIRINO_APPLE_FAILURE_WORKER_STEP
    _ = kirino_apple_record_step_failure(status, KIRINO_OK, &detail)
    detail.limit = limit
    return detail
  }

  func testNativeLimitDetailMapsToNamedBudgetAndKeepsOnlyKnownValues() {
    var limit = KirinoAppleLimitDetail()
    limit.budget = KIRINO_APPLE_BUDGET_INPUT
    limit.kind = KIRINO_MEDIA_UNKNOWN
    limit.reason = KIRINO_APPLE_INPUT_LIMIT_DEADLINE.rawValue
    limit.used = 9
    limit.used_valid = true
    limit.limit = 99
    let diagnostic = PlaybackDiagnostic(stepDetail(KIRINO_LIMIT, limit: limit), generation: 3)
    XCTAssertEqual(diagnostic.cause, .budget(.init(budget: .input(.deadline), used: 9)))
    XCTAssertTrue(diagnostic.reachedLimit)

    limit.budget = KIRINO_APPLE_BUDGET_DECODER
    limit.kind = KIRINO_MEDIA_VIDEO
    limit.reason = KIRINO_DECODE_RESOURCE_LIMIT.rawValue
    limit.used_valid = false
    XCTAssertEqual(
      PlaybackDiagnostic(stepDetail(KIRINO_LIMIT, limit: limit), generation: 3).cause,
      .budget(.init(budget: .decoder(.resourceLimit), kind: .video)))

    limit.budget = KIRINO_APPLE_BUDGET_CODEC_RECOVERY
    limit.reason = 99
    XCTAssertEqual(
      PlaybackDiagnostic(stepDetail(KIRINO_LIMIT, limit: limit), generation: 3).cause,
      .budget(.init(budget: .codecRecovery(.unknown), kind: .video)))
  }

  func testLimitWithoutRecordedBudgetIsUnnamed() {
    let diagnostic = PlaybackDiagnostic(stepDetail(KIRINO_LIMIT), generation: 1)
    XCTAssertEqual(diagnostic.cause, .unnamedLimit)
    XCTAssertTrue(diagnostic.reachedLimit)
    XCTAssertNil(PlaybackDiagnostic(stepDetail(KIRINO_IO_ERROR), generation: 1).cause)
  }

  func testInvalidDataStepIsRecoverableWorkerEvidence() {
    let diagnostic = PlaybackDiagnostic(
      stepDetail(KIRINO_INVALID_DATA), generation: 4, recoverable: true)
    XCTAssertEqual(diagnostic.cause, .invalidData)
    XCTAssertTrue(diagnostic.recoverable)
    XCTAssertEqual(diagnostic.origin, .workerStep)
    XCTAssertEqual(diagnostic.context?.generation, 4)
    XCTAssertFalse(diagnostic.reachedLimit)
  }

  func testRejectedCaptionNamesItsStatusAndCountsOnlyALimitAsReached() {
    let limited = PlaybackDiagnostic.captionRejected(KIRINO_LIMIT, generation: 2)
    XCTAssertEqual(limited.cause, .captionRejected(status: Int32(KIRINO_LIMIT.rawValue)))
    XCTAssertTrue(limited.recoverable)
    XCTAssertEqual(limited.origin, .workerStep)
    XCTAssertTrue(limited.reachedLimit)
    let invalid = PlaybackDiagnostic.captionRejected(KIRINO_INVALID_DATA, generation: 2)
    XCTAssertEqual(invalid.cause, .captionRejected(status: Int32(KIRINO_INVALID_DATA.rawValue)))
    XCTAssertFalse(invalid.reachedLimit)
  }

  @OutputActor func testVideoOverflowAndRecoveryLimitAreSeparateCauses() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker()
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let stream = await session.events()
    let observed = Task<[PlaybackDiagnostic], Never> {
      var values: [PlaybackDiagnostic] = []
      for await event in stream {
        if case .diagnostic(let value) = event { values.append(value) }
        if values.count == 3 { break }
      }
      return values
    }
    func progress(overflows: UInt64, recoveryLimits: UInt64) -> WorkerEvent {
      var native = KirinoAppleStepView()
      native.video_recovery_limits = recoveryLimits
      return .progress(
        WorkerProgress(
          epoch: 0, audioDrained: false, videoDrained: false, inputBytes: 0,
          audioRevision: 0, videoRevision: 0, videoOverflows: overflows,
          metrics: WorkerMetrics(native)), generation: generation)
    }
    _ = await session.receive(progress(overflows: 1, recoveryLimits: 0))
    _ = await session.receive(progress(overflows: 2, recoveryLimits: 1))
    let diagnostics = await observed.value
    await session.stop()
    XCTAssertEqual(diagnostics.map(\.cause), [.videoOverflow, .videoOverflow, .videoRecoveryLimit])
    XCTAssertTrue(diagnostics.allSatisfy { $0.recoverable && $0.origin == .workerStep })
    XCTAssertTrue(diagnostics.allSatisfy { $0.context?.generation == generation })
  }
}
