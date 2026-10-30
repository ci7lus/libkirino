// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class VideoSelectionTests: XCTestCase, @unchecked Sendable {
  @OutputActor func testEpochCompletionDoesNotOpenNewerVideoFlushGate() async throws {
    let backend = FakeOutput()
    let output = AppleOutput(backend: backend)
    let epoch = Task { await output.flush(at: .zero, epoch: 1) }
    inputAssertTrue(await backend.waitForFlush())
    let video = Task { await output.flushVideo(keepingClock: true, revision: 1) }
    await Task.yield()
    backend.completeFlush()
    inputAssertTrue(await epoch.value)
    let deadline = ContinuousClock.now + .seconds(1)
    while backend.physicalFlushCount < 2 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertEqual(backend.physicalFlushCount, 2)
    let sample = try SyntheticSamples.video()
    inputAssertEqual(
      output.enqueueVideo(sample, output: .normal, epoch: 1, revision: 1), .backpressure)
    inputAssertEqual(output.enqueueAudio(try SyntheticSamples.audio(), epoch: 1), .accepted)
    backend.completeFlush()
    inputAssertTrue(await video.value)
    inputAssertEqual(
      output.enqueueVideo(sample, output: .normal, epoch: 1, revision: 1), .accepted)
  }

  @OutputActor func testBothDisabledSuspendStalledReadAndRemainCancellable() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let bytes = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let server = try HTTPFixtureServer(
      .persistentDelayed, body: bytes, initialBytes: bytes.count)
    defer { server.stop() }
    let worker = MediaWorker(limits: PlaybackLimits(maxRecoveryMilliseconds: 500))
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while worker.waitingReaders == 0 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(worker.waitingReaders, 1)
    try await session.selectVideo(.disabled)
    await applied(session, revision: 1)
    try await session.selectAudio(.disabled)
    await waitForAudioSelection(session, revision: 1)
    let position = backend.currentTime
    try await Task.sleep(for: .milliseconds(800))
    inputAssertEqual(worker.waitingReaders, 0)
    inputAssertEqual(server.requests.count, 1)
    inputAssertEqual(server.activeConnections, 1)
    inputAssertEqual(backend.currentTime, position)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(await session.state, .playing)
    await session.stop()
    await worker.join()
    inputAssertEqual(await session.activeWorkers, 0)
  }

  func testWorkerServicesSelectionAfterReadAheadEOF() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let worker = MediaWorker()
    let finished = expectation(description: "new video and second EOF after selection")
    let controls = worker.events.consumeSelectionResults()
    defer {
      controls.cancel()
      worker.cancel()
    }
    let consumer = Task {
      var source: PlaybackSourceID?
      var ends = 0
      var videos = 0
      for await event in worker.events {
        switch event {
        case .catalog(let catalog, _):
          source = catalog.sourceID
          worker.selectVideo(
            VideoSelectionCommand(
              AudioSelectionCommand(
                sourceID: catalog.sourceID,
                requestRevision: 1, target: .disabled, dualMono: .default,
                position: .invalid)))
        case .media(let media, _) where media.kind == .video:
          inputAssertEqual(media.videoRevision, 2)
          videos += 1
        case .ended:
          ends += 1
          if ends == 1, let source {
            worker.selectVideo(
              VideoSelectionCommand(
                AudioSelectionCommand(
                  sourceID: source,
                  requestRevision: 2, target: .automatic, dualMono: .default,
                  position: PlaybackTime(value: 1, timescale: 2))))
          }
        case .failed(let failure, _, _): XCTFail("worker failed: \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
        if ends == 2 {
          XCTAssertGreaterThan(videos, 0)
          finished.fulfill()
          break
        }
      }
    }
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts")))),
      purpose: .prepare, service: .automatic, generation: 1)
    await fulfillment(of: [finished], timeout: 3)
    worker.cancel()
    consumer.cancel()
    await worker.join()
  }

  @OutputActor func testStaleVideoAndEOFDoNotApplyAfterNewAcknowledgement() async throws {
    let worker = FakeMediaWorker()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    worker.automaticallyAcknowledgeSelection = false
    let generation = await session.generation
    try await session.play()
    try await session.selectVideo(.disabled)
    try await session.selectVideo(.automatic)
    let old = TrackSelectionResult(
      sourceID: catalog.sourceID, requestRevision: 1, appliedRevision: 1,
      outputRevision: 7, appliedTrack: nil, availability: .disabled, reason: nil)
    _ = await session.receive(.videoSelection(old, generation: generation))
    inputAssertEqual(await session.videoSelectionSnapshot.availability, .pending)
    let applied = TrackSelectionResult(
      sourceID: catalog.sourceID, requestRevision: 2, appliedRevision: 2,
      outputRevision: 9, appliedTrack: .fixture(100), availability: .available, reason: nil)
    _ = await session.receive(.videoSelection(applied, generation: generation))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.video(), kind: .video,
          trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024,
          videoRevision: 0), generation: generation))
    inputAssertEqual(await session.pendingMediaBytes, 0)
    _ = await session.receive(
      .ended(generation: generation, audioRevision: 0, videoRevision: 0))
    inputAssertEqual(await session.state, .playing)
    await session.stop()
  }
  @OutputActor func testVideoFlushDoesNotBlockAudioOrMoveClock() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    _ = await output.flush(at: CMTime(value: 10, timescale: 1), epoch: 1)
    output.setRate(1, at: .invalid)
    let audioFlushes = backend.audioFlushCount
    backend.autoComplete = false
    let flushing = Task { await output.flushVideo(keepingClock: true, revision: 9) }
    inputAssertTrue(await backend.waitForFlush())
    let sample = try SyntheticSamples.audio(at: backend.currentTime)
    inputAssertEqual(output.enqueueAudio(sample, epoch: 1), .accepted)
    inputAssertEqual(backend.audioFlushCount, audioFlushes)
    inputAssertEqual(backend.rate, 1)
    inputAssertEqual(backend.currentTime, CMTime(value: 10, timescale: 1))
    backend.completeFlush()
    inputAssertTrue(await flushing.value)
    inputAssertEqual(
      output.enqueueVideo(sample, output: .normal, epoch: 1, revision: 8), .stale)
  }

  @OutputActor func testIndependentSelectionAndBothDisabledKeepClockPosition() async throws {
    let worker = FakeMediaWorker()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let pts = CMTime(value: 10, timescale: 1)
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(at: pts), kind: .audio,
      trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await session.receive(.media(audio, generation: generation))
    try await session.play()
    let audioFlushes = backend.audioFlushCount
    try await session.selectVideo(.disabled)
    await applied(session, revision: 1)
    inputAssertEqual(backend.rate, 1)
    inputAssertEqual(backend.audioFlushCount, audioFlushes)
    let old = OwnedMedia(
      sample: try SyntheticSamples.video(at: pts), kind: .video,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await session.receive(.media(old, generation: generation))
    inputAssertEqual(await session.pendingMediaBytes, 0)
    try await session.selectAudio(.disabled)
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.audioSelectionSnapshot.appliedRevision != 1,
      ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(await session.state, .playing)
    try await session.selectVideo(.automatic)
    await applied(session, revision: 2)
    inputAssertEqual(worker.latestVideoSelection?.position.value, pts.value)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .disabled)
    let late = OwnedMedia(
      sample: try SyntheticSamples.video(at: CMTime(value: 9, timescale: 1)),
      kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024,
      videoRevision: 2)
    _ = await session.receive(.media(late, generation: generation))
    let drained = ContinuousClock.now + .seconds(1)
    while await session.pendingMediaBytes != 0, ContinuousClock.now < drained {
      await Task.yield()
    }
    inputAssertEqual(backend.videoPTS.count, 0)
    inputAssertEqual(await session.pendingMediaBytes, 0)
    await session.stop()
  }

  func testNativeEOFFirstVideoReenableReplaysOnlyVideo() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let driver = FileInput(url: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    _ = try await driver.open()
    try await withCheckedThrowingContinuation { (done: CheckedContinuation<Void, Error>) in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          var source = input.source
          var raw: OpaquePointer?
          inputAssertEqual(kirino_apple_worker_open(&source, nil, &raw), KIRINO_OK)
          let worker = try XCTUnwrap(raw)
          defer {
            kirino_apple_worker_destroy(worker)
            withExtendedLifetime(input) {}
          }
          let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
          defer { kirino_media_catalog_release(catalog) }
          let sourceID = kirino_media_catalog_view(catalog)!.pointee.source
          var command = KirinoVideoSelectionCommand()
          command.source = sourceID
          command.mode = KIRINO_SELECT_DISABLED
          command.revision = 1
          var result = KirinoSelectionResult()
          inputAssertEqual(
            kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
          var ended = false
          for _ in 0..<10000 {
            var media: OpaquePointer?
            let status = receiveNextNativeMedia(worker, &media)
            if let media {
              inputAssertEqual(
                kirino_apple_media_view(media)!.pointee.kind, KIRINO_MEDIA_AUDIO)
              kirino_apple_media_release(media)
            }
            if status == KIRINO_END {
              ended = true
              break
            }
          }
          inputAssertTrue(ended)
          var audioBefore = KirinoSelectionResult()
          kirino_apple_worker_audio_selection(worker, &audioBefore)
          command.mode = KIRINO_SELECT_AUTOMATIC
          command.revision = 2
          command.position = KirinoTime(value: 1, timescale: 2, epoch: 0, valid: true)
          inputAssertEqual(
            kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
          inputAssertEqual(result.state, KIRINO_SELECTION_AVAILABLE)
          var videos = 0
          for _ in 0..<10000 {
            var media: OpaquePointer?
            let status = receiveNextNativeMedia(worker, &media)
            if let media {
              let view = kirino_apple_media_view(media)!.pointee
              inputAssertEqual(view.kind, KIRINO_MEDIA_VIDEO)
              inputAssertEqual(view.video_revision, result.media_revision)
              let sample = kirino_apple_media_sample(media)!
              let end = CMTimeAdd(
                CMSampleBufferGetPresentationTimeStamp(sample),
                CMSampleBufferGetDuration(sample))
              XCTAssertGreaterThan(
                CMTimeCompare(end, CMTime(value: 1, timescale: 2)), 0)
              videos += 1
              kirino_apple_media_release(media)
            }
            if status == KIRINO_END { break }
          }
          XCTAssertGreaterThan(videos, 0)
          var audioAfter = KirinoSelectionResult()
          kirino_apple_worker_audio_selection(worker, &audioAfter)
          inputAssertEqual(audioBefore.media_revision, audioAfter.media_revision)
          inputAssertEqual(
            audioBefore.applied_track.value, audioAfter.applied_track.value)
          done.resume()
        } catch { done.resume(throwing: error) }
      }
    }
  }
  private func applied(_ session: PlaybackSession, revision: UInt64) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.videoSelectionSnapshot.appliedRevision != revision,
      ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertEqual(await session.videoSelectionSnapshot.appliedRevision, revision)
  }

  func testVideoSwitchKeepsUninterruptedAudioAndReplacesKDIdentity() async throws {
    let expected = try await nativeFile(".local/acceptance/two-video.ts") { worker in
      var samples = 0
      for _ in 0..<20000 {
        var media: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &media)
        if let media {
          if kirino_apple_media_view(media)!.pointee.kind == KIRINO_MEDIA_AUDIO {
            samples += CMSampleBufferGetNumSamples(kirino_apple_media_sample(media)!)
          }
          kirino_apple_media_release(media)
        }
        if status == KIRINO_END { break }
      }
      return samples
    }
    try await nativeFile(".local/acceptance/two-video.ts") { worker in
      let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
      defer { kirino_media_catalog_release(catalog) }
      let view = kirino_media_catalog_view(catalog)!.pointee
      let tracks = UnsafeBufferPointer(start: view.tracks, count: view.track_count)
        .filter { $0.kind == KIRINO_MEDIA_VIDEO }
      inputAssertEqual(tracks.count, 2)
      var command = KirinoVideoSelectionCommand()
      command.source = view.source
      command.mode = KIRINO_SELECT_SPECIFIED
      command.track = try XCTUnwrap(tracks.last).id
      command.revision = 1
      var result = KirinoSelectionResult()
      var changed = false
      var newVideo = false
      var videos = 0
      var audio = 0
      var previousAudio = CMTime.invalid
      for _ in 0..<20000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw {
          let media = kirino_apple_media_view(raw)!.pointee
          let sample = kirino_apple_media_sample(raw)!
          let pts = CMSampleBufferGetPresentationTimeStamp(sample)
          if media.kind == KIRINO_MEDIA_AUDIO {
            inputAssertEqual(media.audio_revision, 0)
            if previousAudio.isNumeric {
              XCTAssertGreaterThan(CMTimeCompare(pts, previousAudio), 0)
            }
            previousAudio = pts
            audio += CMSampleBufferGetNumSamples(sample)
          } else {
            if changed {
              inputAssertEqual(media.track_id.value, command.track.value)
              inputAssertEqual(media.video_revision, result.media_revision)
              let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(sample))
              inputAssertEqual(
                CMVideoFormatDescriptionGetDimensions(format).width, 640)
              newVideo = true
            }
            videos += 1
            if !changed && videos == 8 {
              command.position = KirinoTime(
                value: pts.value, timescale: pts.timescale, epoch: media.epoch,
                valid: true)
              inputAssertEqual(
                kirino_apple_worker_select_video(worker, &command, &result),
                KIRINO_OK)
              inputAssertEqual(result.state, KIRINO_SELECTION_AVAILABLE)
              changed = true
            }
          }
          kirino_apple_media_release(raw)
        }
        if status == KIRINO_END { break }
        inputAssertTrue(
          status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_INVALID_DATA)
      }
      inputAssertTrue(changed)
      inputAssertTrue(newVideo)
      inputAssertEqual(audio, expected)
    }
  }

  func testVideoPMTDisappearanceAndAutomaticRetarget() async throws {
    for specified in [false, true] {
      try await nativeFile(".local/acceptance/pmt.ts") { worker in
        var first = KirinoSelectionResult()
        kirino_apple_worker_video_selection(worker, &first)
        var controlRevision = first.media_revision
        if specified {
          var command = KirinoVideoSelectionCommand()
          command.source = first.source
          command.track = first.applied_track
          command.mode = KIRINO_SELECT_SPECIFIED
          command.revision = 1
          var result = KirinoSelectionResult()
          inputAssertEqual(
            kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
          controlRevision = result.media_revision
        }
        var changed = false
        var laterAudio = false
        var oldVideo = false
        var successorVideo = false
        for _ in 0..<20000 {
          var raw: OpaquePointer?
          let status = receiveNextNativeMedia(worker, &raw)
          var result = KirinoSelectionResult()
          kirino_apple_worker_video_selection(worker, &result)
          inputAssertEqual(result.requested_revision, specified ? 1 : 0)
          inputAssertEqual(result.media_revision, controlRevision)
          if let raw {
            let media = kirino_apple_media_view(raw)!.pointee
            if media.kind == KIRINO_MEDIA_VIDEO {
              inputAssertEqual(media.track_id.source.value, first.source.value)
              inputAssertEqual(media.video_revision, controlRevision)
              if media.track_id.value == first.applied_track.value {
                oldVideo = true
              } else {
                successorVideo = true
                inputAssertFalse(specified)
                inputAssertEqual(media.track_id.value, result.applied_track.value)
              }
            }
          }
          if result.applied_track.value != first.applied_track.value {
            changed = true
            inputAssertEqual(
              result.state,
              specified ? KIRINO_SELECTION_UNAVAILABLE : KIRINO_SELECTION_AVAILABLE)
            inputAssertEqual(
              result.reason,
              specified ? KIRINO_SELECTION_TRACK_MISSING : KIRINO_SELECTION_NO_REASON)
            if let raw {
              let media = kirino_apple_media_view(raw)!.pointee
              if media.kind == KIRINO_MEDIA_AUDIO {
                laterAudio = true
              }
            }
          }
          if let raw { kirino_apple_media_release(raw) }
          if status == KIRINO_END { break }
        }
        inputAssertTrue(changed)
        inputAssertTrue(laterAudio)
        inputAssertTrue(oldVideo)
        inputAssertEqual(successorVideo, !specified)
      }
    }
  }

  func testEOFBeforeAlignedVideoReportsUnavailable() async throws {
    try await nativeFile(".local/fixtures/avc-stereo.ts") { worker in
      var last = CMTime.zero
      for _ in 0..<10000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw {
          if kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_VIDEO {
            let sample = kirino_apple_media_sample(raw)!
            last = CMTimeAdd(
              CMSampleBufferGetPresentationTimeStamp(sample),
              CMSampleBufferGetDuration(sample))
          }
          kirino_apple_media_release(raw)
        }
        if status == KIRINO_END { break }
      }
      var result = KirinoSelectionResult()
      kirino_apple_worker_video_selection(worker, &result)
      var command = KirinoVideoSelectionCommand()
      command.source = result.source
      command.mode = KIRINO_SELECT_DISABLED
      command.revision = 1
      inputAssertEqual(kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
      let target = CMTimeAdd(last, CMTime(value: 1, timescale: 1))
      command.position = KirinoTime(
        value: target.value, timescale: target.timescale, epoch: 0, valid: true)
      command.mode = KIRINO_SELECT_AUTOMATIC
      command.revision = 2
      inputAssertEqual(kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
      for _ in 0..<10000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw {
          XCTFail("video past the recording end")
          kirino_apple_media_release(raw)
        }
        if status == KIRINO_END { break }
      }
      kirino_apple_worker_video_selection(worker, &result)
      inputAssertEqual(result.state, KIRINO_SELECTION_UNAVAILABLE)
      inputAssertEqual(result.reason, KIRINO_SELECTION_ALIGNMENT_LIMIT)
    }
  }

  private func nativeFile<T: Sendable>(
    _ file: String, _ body: @escaping @Sendable (OpaquePointer) throws -> T
  ) async throws -> T {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let driver = FileInput(url: root.appendingPathComponent(file))
    _ = try await driver.open()
    return try await withCheckedThrowingContinuation { (done: CheckedContinuation<T, Error>) in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          var source = input.source
          var raw: OpaquePointer?
          inputAssertEqual(kirino_apple_worker_open(&source, nil, &raw), KIRINO_OK)
          let worker = try XCTUnwrap(raw)
          defer {
            kirino_apple_worker_destroy(worker)
            withExtendedLifetime(input) {}
          }
          done.resume(returning: try body(worker))
        } catch { done.resume(throwing: error) }
      }
    }
  }
}
