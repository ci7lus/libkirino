// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

final class AudioStagingTests: XCTestCase, @unchecked Sendable {
  @MainActor private func setup(
    kinds: [PlaybackTrack.Kind] = [.video, .audio], limits: PlaybackLimits = PlaybackLimits()
  ) async throws -> (PlaybackSession, FakeOutput, UInt64) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: kinds)
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { worker })
    _ = try await session.prepare(.file(URL(fileURLWithPath: "/fixture")))
    return (session, backend, await session.generation)
  }

  private func media(
    _ kind: PlaybackTrack.Kind, at seconds: Int64, bytes: Int = 12288,
    nativeEpoch: UInt64 = 0, audioRevision: UInt64 = 0
  ) throws -> OwnedMedia {
    let pts = CMTime(value: seconds, timescale: 1)
    return OwnedMedia(
      sample: try kind == .video
        ? SyntheticSamples.video(at: pts) : SyntheticSamples.audio(at: pts),
      kind: kind, trackID: kind == .video ? 100 : 101, nativeEpoch: nativeEpoch, formatID: 1,
      bytes: bytes, audioRevision: audioRevision)
  }

  @MainActor func testAudioDrainsWhileEarlierVideoIsBlockedWithoutDuplicates() async throws {
    let (session, backend, generation) = try await setup()
    backend.videoResult = .backpressure
    inputAssertTrue(await session.receive(.media(try media(.video, at: 2), generation: generation)))
    try await session.play()
    inputAssertTrue(await session.receive(.media(try media(.video, at: 3), generation: generation)))
    inputAssertTrue(await session.receive(.media(try media(.audio, at: 1), generation: generation)))
    inputAssertTrue(await session.receive(.media(try media(.audio, at: 2), generation: generation)))
    inputAssertEqual(
      backend.audioPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    inputAssertEqual(backend.videoPTS, [])
    backend.videoResult = .accepted
    _ = await session.pump()
    _ = await session.pump()
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 2, timescale: 1), CMTime(value: 3, timescale: 1)])
    inputAssertEqual(backend.audioPTS.count, 2)
    await session.stop()
  }

  @MainActor func testStartupEnqueuesAudioBeforePositiveClockAndUsesEarliestPTS() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(await session.receive(.media(try media(.video, at: 5), generation: generation)))
    inputAssertTrue(await session.receive(.media(try media(.audio, at: 4), generation: generation)))
    var firstPositive: (CMTime, Int)?
    backend.onRate = { rate in
      if rate > 0, firstPositive == nil {
        firstPositive = (backend.currentTime, backend.audioPTS.count)
      }
    }
    try await session.play()
    inputAssertEqual(firstPositive?.0, CMTime(value: 4, timescale: 1))
    inputAssertEqual(firstPositive?.1, 1)
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    await session.stop()
  }

  @MainActor func testStartupWaitsForAdvertisedAudioAfterVideoArrives() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.videoPTS, [])
    inputAssertTrue(await session.receive(.media(try media(.audio, at: 4), generation: generation)))
    inputAssertEqual(backend.currentTime, CMTime(value: 4, timescale: 1))
    inputAssertEqual(backend.rate, 1)
    inputAssertEqual(backend.audioPTS.count, 1)
    await session.stop()
  }

  @MainActor func testAdvertisedButAbsentAudioFallsBackAtEOF() async throws {
    let (session, backend, generation) = try await setup()
    inputAssertTrue(await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    _ = await session.receive(.ended(generation: generation))
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @MainActor func testAdvertisedButAbsentAudioFallsBackAtCapacityWithoutLosingIncoming()
    async throws
  {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let (session, backend, generation) = try await setup(limits: limits)
    inputAssertTrue(await session.receive(.media(try media(.video, at: 5), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.rate, 0)
    let next = WorkerEvent.media(try media(.video, at: 6), generation: generation)
    inputAssertFalse(await session.receive(next))
    inputAssertEqual(backend.videoPTS, [CMTime(value: 5, timescale: 1)])
    inputAssertTrue(await session.receive(next))
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 5, timescale: 1), CMTime(value: 6, timescale: 1)])
    inputAssertTrue(await session.peakPendingBytes <= limits.maxPendingBytes)
    await session.stop()
  }

  @MainActor func testCountLimitReservesOneAcknowledgedWorkerEvent() async throws {
    let limits = PlaybackLimits(maxMediaBytes: 16, maxPendingBytes: 1024)
    let (session, _, generation) = try await setup(kinds: [.video], limits: limits)
    for seconds in 0..<31 {
      inputAssertTrue(
        await session.receive(
          .media(try media(.video, at: Int64(seconds), bytes: 1), generation: generation)))
    }
    let incoming = WorkerEvent.media(try media(.video, at: 31, bytes: 1), generation: generation)
    inputAssertFalse(await session.receive(incoming))
    inputAssertEqual(await session.peakPendingBytes, 32)
    try await session.play()
    inputAssertTrue(await session.receive(incoming))
    await session.stop()
  }

  @MainActor func testByteLimitReservesMaximumIncomingAndRetainsStagedMedia() async throws {
    let limits = PlaybackLimits(maxMediaBytes: 16384, maxPendingBytes: 32768)
    let (session, backend, generation) = try await setup(kinds: [.video], limits: limits)
    inputAssertTrue(await session.receive(.media(try media(.video, at: 1), generation: generation)))
    let incoming = WorkerEvent.media(try media(.video, at: 2), generation: generation)
    inputAssertFalse(await session.receive(incoming))
    inputAssertEqual(await session.state, .ready)
    inputAssertTrue(await session.peakPendingBytes <= limits.maxPendingBytes)
    try await session.play()
    inputAssertTrue(await session.receive(incoming))
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 1, timescale: 1), CMTime(value: 2, timescale: 1)])
    await session.stop()
  }

  @MainActor func testAudioOnlyStartupDoesNotWaitForVideo() async throws {
    let (session, backend, generation) = try await setup(kinds: [.audio])
    inputAssertTrue(await session.receive(.media(try media(.audio, at: 1), generation: generation)))
    try await session.play()
    inputAssertEqual(backend.audioPTS, [CMTime(value: 1, timescale: 1)])
    inputAssertEqual(backend.rate, 1)
    await session.stop()
  }
}
