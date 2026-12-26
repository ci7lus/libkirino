// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

/// What steady playback may skip between two pumps.
final class SteadySupplyTests: XCTestCase, @unchecked Sendable {
  private func audio(at pts: CMTime, frames: Int) throws -> OwnedMedia {
    OwnedMedia(
      sample: try SyntheticSamples.audio(at: pts, frames: frames), kind: .audio,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: frames * 4)
  }

  func testAudioWaitsOnlyWithEnoughLead() {
    let limits = PlaybackLimits()
    let enough = CMTime(value: 300, timescale: 1000)
    XCTAssertTrue(limits.audioCanWait(lead: enough, rate: 1))
    XCTAssertFalse(limits.audioCanWait(lead: CMTime(value: 200, timescale: 1000), rate: 1))
    XCTAssertFalse(limits.audioCanWait(lead: enough, rate: 2))
    XCTAssertFalse(limits.audioCanWait(lead: .invalid, rate: 1))
  }

  func testFullRendererIsNotAskedOnEveryPump() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = PlaybackSession(
      output: await AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    // One second of audio, then two short buffers.
    let start = CMTime(value: 10, timescale: 1)
    let next = CMTime(value: 11, timescale: 1)
    let last = CMTimeAdd(next, CMTime(value: 1024, timescale: 48000))
    _ = await session.receive(.media(try audio(at: start, frames: 48000), generation: generation))
    try await session.play()
    try await eventually { await backend.audioPTS == [start] }
    try await Task.sleep(for: .milliseconds(50))

    let accepted = await OutputActor.run {
      backend.audioResult = .backpressure
      return backend.audioAttempts
    }
    _ = await session.receive(.media(try audio(at: next, frames: 1024), generation: generation))
    try await eventually { await backend.audioAttempts > accepted }
    let refused = ContinuousClock.now
    try await Task.sleep(for: .milliseconds(400))
    let pauses = refused.duration(to: .now) / PlaybackLimits().audioRefusalPause
    let whileFull = await backend.audioAttempts
    XCTAssertLessThanOrEqual(
      whileFull - accepted, 1 + Int(pauses.rounded(.up)), "a full renderer needs time to drain")

    // It is asked again even if the clock has not moved.
    await OutputActor.run { backend.audioResult = .accepted }
    try await eventually { await backend.audioPTS == [start, next] }

    // With little audio left, every pump asks again.
    let before = await OutputActor.run {
      backend.audioResult = .backpressure
      backend.currentTime = CMTimeSubtract(last, CMTime(value: 100, timescale: 1000))
      return backend.audioAttempts
    }
    _ = await session.receive(.media(try audio(at: last, frames: 1024), generation: generation))
    let low = ContinuousClock.now
    try await eventually { await backend.audioAttempts >= before + 4 }
    XCTAssertLessThan(low.duration(to: .now), PlaybackLimits().audioRefusalPause * 3)
    await session.stop()
  }

  func testCaptionRequestCoversOneDisplayRefresh() {
    let scope = CaptionScope(generation: 3, revision: 5)
    func at(_ milliseconds: Int64, epoch: UInt64 = 6) -> PlaybackTime {
      PlaybackTime(CMTime(value: milliseconds, timescale: 1000), epoch: epoch)
    }
    let request = PlaybackSession.CaptionClockRequest(
      position: at(1000), source: nil, scope: scope, nativeEpoch: 4, videoRevision: 2,
      history: MediaEvidenceHistory(maxRecordsPerKind: 4))
    func covers(_ position: PlaybackTime, scope other: CaptionScope? = nil) -> Bool {
      request.covers(
        position, within: .milliseconds(16), scope: other ?? scope, nativeEpoch: 4,
        videoRevision: 2)
    }
    XCTAssertTrue(covers(at(1000)))
    XCTAssertTrue(covers(at(1015)))
    XCTAssertFalse(covers(at(1016)))
    XCTAssertFalse(covers(at(999)), "a clock that moved back needs a new request")
    XCTAssertFalse(covers(at(1001, epoch: 7)))
    XCTAssertFalse(covers(at(1001), scope: CaptionScope(generation: 3, revision: 6)))
  }

  private func eventually(_ condition: () async -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(1)
    while await !condition(), ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(2))
    }
    inputAssertEqual(await condition(), true)
  }
}
