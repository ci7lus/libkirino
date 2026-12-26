// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// A capability event reports a change an app can act on, not how far the input was read.
final class CapabilityChangeTests: XCTestCase, @unchecked Sendable {
  private static let fixture = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    .appendingPathComponent(".local/fixtures/group2-base.ts")

  private func time(_ change: (inout KirinoRecordingTimeInfo) -> Void = { _ in })
    -> KirinoRecordingTimeInfo
  {
    var time = KirinoRecordingTimeInfo()
    time.source.value = 7
    time.observed_start = .init(value: 1, timescale: 1, epoch: 0, valid: true)
    time.observed_end = .init(value: 2, timescale: 1, epoch: 0, valid: true)
    time.observed_end_offset = 1000
    time.origin_observed = true
    change(&time)
    return time
  }

  private func capabilities(
    _ time: KirinoRecordingTimeInfo, revision: UInt64 = 1, finite: Bool = false,
    knownTimeRange: SeekTimeRange? = nil
  ) throws -> InputCapabilitySnapshot {
    InputCapabilitySnapshot(
      sourceID: .init(value: 7), revision: revision, finite: finite, reopenable: true,
      byteLength: nil, byteSeek: .unavailable, timeSeek: .unavailable,
      knownTimeRange: knownTimeRange, identityEvidence: .init(confidence: .uncertain, basis: .none),
      evidence: .httpResponse,
      recordingTime: RecordingTimeInformation(time))
  }

  func testReadingFurtherIsNotAnActionableChange() throws {
    let before = try capabilities(time())
    let read = try capabilities(
      time {
        $0.revision = 9
        $0.observed_end = .init(value: 5, timescale: 1, epoch: 0, valid: true)
        $0.observed_end_offset = 90_000
        $0.read_bytes = 90_000
        $0.read_count = 12
        $0.elapsed_milliseconds = 40
      }, revision: 2)
    XCTAssertNotEqual(before, read)
    XCTAssertTrue(read.differsOnlyInReadProgress(from: before))
  }

  func testEveryOtherDifferenceIsAnActionableChange() throws {
    let before = try capabilities(time())
    let range = SeekTimeRange(
      evidence: .containerTiming, start: PlaybackTime(value: 0, timescale: 1),
      end: PlaybackTime(value: 30, timescale: 1))
    let changes: [(String, InputCapabilitySnapshot)] = [
      ("finite", try capabilities(time(), finite: true)),
      ("range", try capabilities(time(), knownTimeRange: range)),
      (
        "duration",
        try capabilities(
          time { $0.duration = .init(value: 30, timescale: 1, epoch: 0, valid: true) })
      ),
      ("confidence", try capabilities(time { $0.confidence = KIRINO_DURATION_ESTIMATED })),
      ("discontinuity", try capabilities(time { $0.media_timeline_discontinuous = true })),
      (
        "start",
        try capabilities(
          time { $0.observed_start = .init(value: 0, timescale: 1, epoch: 0, valid: true) })
      ),
      ("origin", try capabilities(time { $0.origin_observed = false })),
      ("first end", try capabilities(time { $0.observed_end = .init() })),
      ("acquisition", try capabilities(time { $0.head_observation.acquisition_epoch = 2 })),
    ]
    for (name, after) in changes {
      XCTAssertFalse(after.differsOnlyInReadProgress(from: before), name)
      XCTAssertFalse(before.differsOnlyInReadProgress(from: after), name)
    }
  }

  func testReadingLiveInputDoesNotReportCapabilityChanges() async throws {
    try XCTSkipUnless(
      FileManager.default.fileExists(atPath: Self.fixture.path), "TS fixture missing")
    let server = try HTTPFixtureServer(.live, body: try Data(contentsOf: Self.fixture))
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let events = await session.events()
    let changes = Task {
      var count = 0
      for await event in events {
        if case .capabilities = event { count += 1 }
      }
      return count
    }
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .live))))
    try await session.play()

    // The snapshot an app asks for still follows the input.
    let half = UInt64(server.body.count) / 2
    var read: UInt64 = 0
    let deadline = ContinuousClock.now + .seconds(20)
    while read < half, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(50))
      read = await session.inputInformation().recordingTime?.observedEndOffset ?? read
    }
    XCTAssertGreaterThanOrEqual(read, half)
    await session.stop()
    changes.cancel()
    let count = await changes.value
    XCTAssertLessThanOrEqual(count, 3)
  }
}
