// SPDX-License-Identifier: MPL-2.0
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingSeekRateTests: XCTestCase, @unchecked Sendable {
  func testOwnedEvidenceAndInvalidation() {
    var native = KirinoAppleSeekRateInfo()
    native.observation.source.value = 12
    native.observation.acquisition_epoch = 3
    native.epoch = 4
    native.track.source.value = 12
    native.track.value = 8
    native.media_revision = 9
    native.revision = 2
    native.available = true
    native.byte_delta = 18800
    native.interval_us = 1_000_000
    native.anchor_pts = .init(value: 10, timescale: 1, epoch: 4, valid: true)
    native.anchor_offset = 19000
    let owned = RecordingSeekRate(native, generation: 7)
    native.available = false
    native.revision += 1
    let empty = RecordingSeekRate(native, generation: 7)
    XCTAssertEqual(owned.value?.byteDelta, 18800)
    XCTAssertEqual(owned.value?.anchor?.offset, 19000)
    XCTAssertNil(empty.value)
    XCTAssertNotEqual(owned.revision, empty.revision)
    XCTAssertEqual(owned.scope, empty.scope)
    XCTAssertNotEqual(owned.scope, RecordingSeekRate(native, generation: 8).scope)
    native.media_revision += 1
    XCTAssertNotEqual(empty.scope, RecordingSeekRate(native, generation: 7).scope)
  }
  func testInvalidationAndOldGeneration() async throws {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let session = PlaybackSession(
      output: output, workerFactory: { FakeMediaWorker(sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    var native = KirinoAppleSeekRateInfo()
    native.observation.source.value = catalog.sourceID.value
    native.observation.acquisition_epoch = 1
    native.epoch = 1
    native.track = try XCTUnwrap(catalog.tracks.first { $0.kind == .video }).id.native
    native.media_revision = 0
    native.revision = 1
    native.available = true
    native.byte_delta = 100
    native.interval_us = 1_000_000
    native.anchor_pts = .init(value: 10, timescale: 1, epoch: 1, valid: true)
    native.anchor_offset = 1000
    let first = RecordingSeekRate(native, generation: generation)
    _ = await session.receive(
      .progress(
        WorkerProgress(
          seekRate: first, epoch: 1,
          audioDrained: false, videoDrained: false, inputBytes: 100,
          audioRevision: 0, videoRevision: 0, videoOverflows: 0), generation: generation))
    inputAssertEqual(await session.recordingSeekRate, first)
    native.revision += 1
    native.available = false
    let second = RecordingSeekRate(native, generation: generation)
    _ = await session.receive(
      .progress(
        WorkerProgress(
          seekRate: second, epoch: 1,
          audioDrained: false, videoDrained: false, inputBytes: 100,
          audioRevision: 0, videoRevision: 0, videoOverflows: 0), generation: generation))
    inputAssertEqual(await session.recordingSeekRate, second)
    await session.stop()
    _ = await session.receive(
      .progress(
        WorkerProgress(
          seekRate: first, epoch: 1,
          audioDrained: false, videoDrained: false, inputBytes: 100,
          audioRevision: 0, videoRevision: 0, videoOverflows: 0), generation: generation))
    inputAssertEqual(await session.recordingSeekRate, nil)
  }

}
