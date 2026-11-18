// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class TrackSelectionTests: XCTestCase, @unchecked Sendable {
  func testCanonicalSelectorPreservesFullSourceAndServiceValues() {
    let id = PlaybackServiceID(
      sourceID: PlaybackSourceID(value: 0x1234_5678_0000_0001),
      value: 0xabcd_ef01_0000_0002)
    let selector = PlaybackServiceSelector.canonical(id).native
    XCTAssertEqual(selector.kind, KIRINO_SERVICE_CANONICAL.rawValue)
    XCTAssertEqual(selector.value.canonical.source.value, id.sourceID.value)
    XCTAssertEqual(selector.value.canonical.value, id.value)
  }
  func testNativeSelectionPreservesWrongSourceAndInvalidInputCauses() throws {
    let owner = try SourceIdentity()
    let other = try SourceIdentity()
    let id = PlaybackServiceID(sourceID: other.id, value: 1 << 40)
    XCTAssertThrowsError(
      try NativeAnalysis(identity: owner, transport: .ts, service: .canonical(id))
    ) { error in
      guard let failure = error as? MediaOpenFailure else { return XCTFail("\(error)") }
      XCTAssertEqual(failure.error as? InputFailure, .sourceChanged)
      XCTAssertEqual(failure.phase, .analysisCreate)
      XCTAssertEqual(failure.nativeStatus, KIRINO_SOURCE_CHANGED)
    }
    XCTAssertThrowsError(
      try NativeAnalysis(identity: owner, transport: .ts, service: .ts(serviceID: 0))
    ) { error in
      guard let failure = error as? MediaOpenFailure else { return XCTFail("\(error)") }
      XCTAssertEqual(failure.error as? InputFailure, .invalidRequest)
      XCTAssertEqual(failure.phase, .analysisCreate)
      XCTAssertEqual(failure.nativeStatus, KIRINO_INVALID_DATA)
    }
  }
  private func catalog(
    source: UInt64, tags: [UInt16?], pids: [UInt16]? = nil,
    service: UInt16 = 1
  ) -> PlaybackCatalog {
    let sourceID = PlaybackSourceID(value: source)
    return PlaybackCatalog(
      serviceID: PlaybackServiceID(sourceID: sourceID, value: 1),
      tracks: tags.enumerated().map { index, tag in
        var ts = KirinoTSTrackView()
        ts.transport_stream_id = 7
        ts.service_id = service
        ts.pid = pids?[index] ?? UInt16(100 + index)
        return PlaybackTrack(
          id: PlaybackTrackID(sourceID: sourceID, value: UInt64(index + 1000)),
          kind: .audio, codec: .aac, componentTag: tag, transport: .ts(TSTrackInformation(ts)))
      },
      capabilities: InputCapabilitySnapshot(
        sourceID: sourceID, revision: 1, finite: false, reopenable: true,
        byteLength: nil, byteSeek: .unavailable, timeSeek: .unavailable,
        knownTimeRange: nil,
        identityEvidence: InputIdentityEvidence(confidence: .uncertain, basis: .none),
        evidence: .unobserved), tsServiceID: service)
  }

  func testReconnectResolvesTagAndKeepsOriginalRequest() throws {
    let old = catalog(source: 10, tags: [0x10, 0x11])
    let requested = old.tracks[1].id
    let intent = try TrackSelectionIntent(
      requested: .specified(requested), dualMono: .sub, revision: 9, catalog: old)
    let next = catalog(source: 11, tags: [0x10, 0x11], pids: [300, 400])
    let command = intent.resolve(in: next, position: PlaybackTime(value: 5, timescale: 1))
    inputAssertEqual(intent.requested, .specified(requested))
    inputAssertEqual(command.target, .specified(next.tracks[1].id))
    inputAssertEqual(command.requestRevision, 9)
    inputAssertEqual(command.dualMono, .sub)
    inputAssertEqual(command.position.value, 5)
  }

  func testReconnectRequiresUniqueTagAndSameService() throws {
    for tags: [UInt16?] in [[nil], [0x10]] {
      let old = catalog(source: 10, tags: tags)
      let intent = try TrackSelectionIntent(
        requested: .specified(old.tracks[0].id), dualMono: .default, revision: 1,
        catalog: old)
      let next = catalog(source: 11, tags: [0x10, 0x10])
      inputAssertEqual(
        intent.resolve(in: next, position: .invalid).target,
        .unavailable(tags[0] == nil ? .missingIdentity : .ambiguousIdentity))
    }
    let old = catalog(source: 10, tags: [0x10])
    let intent = try TrackSelectionIntent(
      requested: .specified(old.tracks[0].id), dualMono: .default, revision: 1, catalog: old)
    inputAssertEqual(
      intent.resolve(
        in: catalog(source: 11, tags: [0x10], service: 2),
        position: .invalid
      ).target, .unavailable(.serviceChanged))
  }

  func testRemovedIDDoesNotMatchSameSourceReplacementTag() throws {
    let old = catalog(source: 10, tags: [0x10, 0x11])
    let intent = try TrackSelectionIntent(
      requested: .specified(old.tracks[1].id), dualMono: .main, revision: 1, catalog: old)
    let next = catalog(source: 10, tags: [0x11])
    inputAssertEqual(
      intent.resolve(in: next, position: .invalid).target,
      .unavailable(.trackMissing))
  }

  @OutputActor func testPendingAcknowledgementRejectsOldAudioAndStaleResults() async throws {
    let worker = FakeMediaWorker()
    worker.automaticallyAcknowledgeSelection = false
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let prepared = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .main)
    let pending = await session.audioSelectionSnapshot
    inputAssertEqual(pending.requestedRevision, 1)
    inputAssertEqual(pending.appliedRevision, 0)
    inputAssertEqual(pending.availability, .pending)
    let old = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 10, timescale: 1)),
      kind: .audio, trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await session.receive(.media(old, generation: generation))
    inputAssertEqual(await session.pendingMediaBytes, 0)
    try await session.selectAudio(.specified(.fixture(101)), dualMono: .sub)
    _ = await session.receive(
      .audioSelection(
        TrackSelectionResult(
          sourceID: prepared.sourceID, requestRevision: 1, appliedRevision: 1,
          outputRevision: 7, appliedTrack: .fixture(101), availability: .available,
          reason: nil),
        generation: generation))
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .pending)
    _ = await session.receive(
      .audioSelection(
        TrackSelectionResult(
          sourceID: prepared.sourceID, requestRevision: 2, appliedRevision: 2,
          outputRevision: 8, appliedTrack: .fixture(101), availability: .available,
          reason: nil),
        generation: generation))
    inputAssertEqual(await session.audioSelectionSnapshot.appliedRevision, 2)
    inputAssertEqual(await session.audioSelectionSnapshot.dualMono, .sub)
    let foreign = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 10, timescale: 1)), kind: .audio,
      trackID: PlaybackTrackID(sourceID: PlaybackSourceID(value: 999), value: 101),
      nativeEpoch: 0, formatID: 1, bytes: 1024, audioRevision: 8)
    _ = await session.receive(.media(foreign, generation: generation))
    inputAssertEqual(await session.pendingMediaBytes, 0)
    inputAssertEqual(await session.state, .ready)
    await session.stop()
  }

  @OutputActor func testAudioOnlyDisabledStopsClockAndReenableKeepsPosition() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let pts = CMTime(value: 10, timescale: 1)
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: pts),
          kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024),
        generation: generation))
    try await session.play()
    inputAssertEqual(backend.rate, 1)
    try await session.selectAudio(.disabled)
    await waitApplied(session, revision: 1)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .disabled)
    try await session.selectAudio(.automatic)
    await waitApplied(session, revision: 2)
    inputAssertEqual(worker.latestAudioSelection?.position.value, pts.value)
    inputAssertEqual(backend.currentTime, pts)
    inputAssertEqual(await session.state, .playing)
    await session.stop()
  }

  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private func nativeFile<T: Sendable>(
    _ path: String, maxFrameBytes: Int = 0,
    _ body: @escaping @Sendable (OpaquePointer) throws -> T
  ) async throws -> T {
    let driver = FileInput(url: root.appendingPathComponent(path))
    _ = try await driver.open()
    return try await withCheckedThrowingContinuation {
      (completion: CheckedContinuation<T, Error>) in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          var source = input.source
          var worker: OpaquePointer?
          var configuration = KirinoAppleWorkerConfig()
          configuration.decode.max_frame_bytes = maxFrameBytes
          inputAssertEqual(openTestMediaWorker(&source, &configuration, &worker), KIRINO_OK)
          let handle = try XCTUnwrap(worker)
          defer {
            kirino_apple_worker_destroy(handle)
            withExtendedLifetime(input) {}
          }
          completion.resume(returning: try body(handle))
        } catch { completion.resume(throwing: error) }
      }
    }
  }
  func testNativeDecoderBudgetRefusalRetainsItsCause() async throws {
    try await nativeFile(".local/fixtures/mpeg2-mono.ts", maxFrameBytes: Int.max) { worker in
      var video = KirinoSelectionResult()
      var audio = KirinoSelectionResult()
      kirino_apple_worker_video_selection(worker, &video)
      for _ in 0..<1000 where video.state != KIRINO_SELECTION_UNAVAILABLE {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        if let raw { kirino_apple_media_release(raw) }
        kirino_apple_worker_video_selection(worker, &video)
        if status == KIRINO_END { break }
        XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
      }
      XCTAssertEqual(video.state, KIRINO_SELECTION_UNAVAILABLE)
      XCTAssertEqual(video.reason, KIRINO_SELECTION_DECODER_FAILURE)
      XCTAssertEqual(video.decoder_status, KIRINO_LIMIT)
      XCTAssertEqual(
        TrackSelectionResult(video).reason,
        .decoderFailure(.resourceLimit, reason: .unknown, nativeCode: 0))
      var command = KirinoVideoSelectionCommand()
      command.source = video.source
      command.mode = KIRINO_SELECT_AUTOMATIC
      command.revision = 1
      XCTAssertEqual(kirino_apple_worker_select_video(worker, &command, &video), KIRINO_OK)
      XCTAssertEqual(video.requested_revision, 1)
      XCTAssertEqual(video.state, KIRINO_SELECTION_UNAVAILABLE)
      XCTAssertEqual(video.reason, KIRINO_SELECTION_DECODER_FAILURE)
      XCTAssertEqual(video.decoder_status, KIRINO_LIMIT)
      kirino_apple_worker_audio_selection(worker, &audio)
      XCTAssertEqual(audio.state, KIRINO_SELECTION_AVAILABLE)
    }
  }
  func testNativeDisabledAudioOnlyWaitAndReenable() async throws {
    try await nativeFile(".local/fixtures/p3-audio-only.ts") { worker in
      let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
      defer { kirino_media_catalog_release(catalog) }
      let source = kirino_media_catalog_view(catalog)!.pointee.source
      var command = KirinoAudioSelectionCommand()
      command.source = source
      command.mode = KIRINO_SELECT_DISABLED
      command.revision = 1
      var result = KirinoSelectionResult()
      inputAssertEqual(kirino_apple_worker_select_audio(worker, &command, &result), KIRINO_OK)
      inputAssertEqual(result.state, KIRINO_SELECTION_DISABLED)
      inputAssertTrue(kirino_apple_worker_waiting_for_selection(worker))
      command.mode = KIRINO_SELECT_AUTOMATIC
      command.revision = 2
      command.position = KirinoTime(value: 1, timescale: 2, epoch: 0, valid: true)
      inputAssertEqual(kirino_apple_worker_select_audio(worker, &command, &result), KIRINO_OK)
      inputAssertFalse(kirino_apple_worker_waiting_for_selection(worker))
      inputAssertEqual(result.state, KIRINO_SELECTION_AVAILABLE)
      var gotAudio = false
      for _ in 0..<1000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        defer { if let raw { kirino_apple_media_release(raw) } }
        if let raw {
          let sample = kirino_apple_media_sample(raw)!
          let end = CMTimeAdd(
            CMSampleBufferGetPresentationTimeStamp(sample),
            CMSampleBufferGetDuration(sample))
          XCTAssertGreaterThan(CMTimeCompare(end, CMTime(value: 1, timescale: 2)), 0)
          inputAssertEqual(
            kirino_apple_media_view(raw)!.pointee.audio_revision, result.media_revision)
          gotAudio = true
          break
        }
        if status != KIRINO_AGAIN {
          inputAssertEqual(status, KIRINO_OK)
          break
        }
      }
      inputAssertTrue(gotAudio)
    }
  }
  func testNativeSpecifiedDisappearanceDoesNotFallback() async throws {
    try await nativeFile(".local/acceptance/pmt.ts") { worker in
      let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
      defer { kirino_media_catalog_release(catalog) }
      let view = kirino_media_catalog_view(catalog)!.pointee
      let track = try XCTUnwrap(
        UnsafeBufferPointer(start: view.tracks, count: view.track_count).first {
          $0.kind == KIRINO_MEDIA_AUDIO
        })
      var command = KirinoAudioSelectionCommand()
      command.source = view.source
      command.track = track.id
      command.mode = KIRINO_SELECT_SPECIFIED
      command.revision = 1
      var result = KirinoSelectionResult()
      inputAssertEqual(kirino_apple_worker_select_audio(worker, &command, &result), KIRINO_OK)
      var unavailable = false
      var laterVideo = false
      let controlRevision = result.media_revision
      for _ in 0..<10000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        defer { if let raw { kirino_apple_media_release(raw) } }
        kirino_apple_worker_audio_selection(worker, &result)
        if let raw {
          let media = kirino_apple_media_view(raw)!.pointee
          if media.kind == KIRINO_MEDIA_AUDIO {
            inputAssertEqual(media.track_id.source.value, track.id.source.value)
            inputAssertEqual(media.track_id.value, track.id.value)
            inputAssertEqual(media.audio_revision, controlRevision)
          }
        }
        if result.state == KIRINO_SELECTION_UNAVAILABLE {
          unavailable = true
          let current = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
          let metadata = kirino_media_catalog_view(current)!.pointee
          inputAssertTrue(
            UnsafeBufferPointer(start: metadata.tracks, count: metadata.track_count)
              .contains { $0.kind == KIRINO_MEDIA_AUDIO })
          kirino_media_catalog_release(current)
          inputAssertEqual(result.requested_revision, 1)
          inputAssertEqual(result.reason, KIRINO_SELECTION_TRACK_MISSING)
          inputAssertEqual(result.media_revision, controlRevision)
          inputAssertEqual(result.applied_track.value, 0)
          if let raw, kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_VIDEO {
            laterVideo = true
          }
        }
        if status == KIRINO_END { break }
        inputAssertTrue(
          status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_INVALID_DATA)
      }
      inputAssertTrue(unavailable)
      inputAssertTrue(laterVideo)
    }
  }
  func testNativeAutomaticRetargetKeepsControlRevision() async throws {
    try await nativeFile(".local/acceptance/pmt.ts") { worker in
      var first = KirinoSelectionResult()
      kirino_apple_worker_audio_selection(worker, &first)
      var retargeted = false
      var oldAudio = false
      var newAudio = false
      for _ in 0..<10000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        defer { if let raw { kirino_apple_media_release(raw) } }
        var result = KirinoSelectionResult()
        kirino_apple_worker_audio_selection(worker, &result)
        inputAssertEqual(result.requested_revision, 0)
        inputAssertEqual(result.media_revision, first.media_revision)
        if result.applied_track.value != first.applied_track.value {
          retargeted = true
        }
        if let raw, kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_AUDIO {
          let view = kirino_apple_media_view(raw)!.pointee
          inputAssertEqual(view.track_id.source.value, first.source.value)
          inputAssertEqual(view.audio_revision, first.media_revision)
          if view.track_id.value == first.applied_track.value {
            oldAudio = true
          } else {
            newAudio = true
            inputAssertEqual(view.track_id.value, result.applied_track.value)
          }
        }
        if status == KIRINO_END { break }
      }
      inputAssertTrue(retargeted)
      inputAssertTrue(oldAudio)
      inputAssertTrue(newAudio)
    }
  }

  @OutputActor func testSelectionDuringStalledReadPreservesConnectionAndDisabledWait()
    async throws
  {
    let bytes = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/p3-audio-only.ts"))
    let server = try HTTPFixtureServer(
      .persistentDelayed, body: bytes, initialBytes: bytes.count * 3 / 4 + 1)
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
    try await session.selectAudio(.disabled)
    await waitApplied(session, revision: 1)
    try await Task.sleep(for: .milliseconds(800))
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .disabled)
    inputAssertEqual(backend.rate, 0)
    inputAssertEqual(server.requests.count, 1)
    inputAssertEqual(server.activeConnections, 1)
    inputAssertEqual(worker.waitingReaders, 0)
    try await session.selectAudio(.automatic)
    await waitApplied(session, revision: 2)
    server.releaseDelayedBodies()
    await session.stop()
    await worker.join()
    inputAssertEqual(await session.activeWorkers, 0)
  }
  func testControlNotificationDoesNotLoseSplitTSPESBytes() async throws {
    let expected = try await nativeFile(".local/acceptance/steady.ts") { worker in
      var videos = 0
      var audio = 0
      for _ in 0..<10000 {
        var raw: OpaquePointer?
        let status = receiveNextNativeMedia(worker, &raw)
        defer { if let raw { kirino_apple_media_release(raw) } }
        if let raw {
          if kirino_apple_media_view(raw)!.pointee.kind == KIRINO_MEDIA_VIDEO {
            videos += 1
          } else {
            audio += CMSampleBufferGetNumSamples(kirino_apple_media_sample(raw)!)
          }
        }
        if status == KIRINO_END { break }
      }
      return [videos, audio]
    }
    let bytes = try Data(contentsOf: root.appendingPathComponent(".local/acceptance/steady.ts"))
    let server = try HTTPFixtureServer(
      .rangeDelayed, body: bytes, initialBytes: 32769, stallRange: 262144..<327680)
    defer { server.stop() }
    let worker = MediaWorker(limits: .init(maxPrepareMilliseconds: 1000))
    let receivedSource = SelectionSourceBox()
    let controls = Task {
      for await event in worker.events.selections {
        if case .audioSelection(let value, _) = event {
          await receivedSource.setApplied(value.appliedRevision)
        }
        worker.events.selections.acknowledge()
      }
    }
    defer {
      controls.cancel()
      worker.cancel()
    }
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .recording)))),
      purpose: .prepare, service: .automatic, generation: 1)
    let change = Task {
      let deadline = ContinuousClock.now + .seconds(10)
      while ContinuousClock.now < deadline {
        let ready = await receivedSource.get() != nil
        if worker.waitingReaders == 1 && ready { break }
        await Task.yield()
      }
      inputAssertEqual(worker.waitingReaders, 1)
      let received = await receivedSource.get()
      let sourceID = try XCTUnwrap(received)
      for revision: UInt64 in 1...8 {
        worker.selectAudio(
          AudioSelectionCommand(
            sourceID: sourceID, requestRevision: revision,
            target: .automatic, dualMono: .default, position: .invalid))
        await Task.yield()
      }
      while ContinuousClock.now < deadline {
        if await receivedSource.getApplied() == 8 { break }
        await Task.yield()
      }
      inputAssertEqual(await receivedSource.getApplied(), 8)
      inputAssertEqual(server.activeConnections, 1)
      server.releaseDelayedBodies()
    }
    var videos = 0
    var audio = 0
    var ended = false
    for await event in worker.events {
      switch event {
      case .catalog(let catalog, _): await receivedSource.set(catalog.sourceID)
      case .media(let media, _):
        if media.kind == .video {
          videos += 1
        } else {
          audio += CMSampleBufferGetNumSamples(media.sample)
        }
      case .ended: ended = true
      case .failed(let failure, _, _, _): XCTFail("control interrupted native input: \(failure)")
      default: break
      }
      worker.events.acknowledgeUnstaged(event)
      if ended { break }
    }
    try await change.value
    worker.cancel()
    await worker.join()
    inputAssertTrue(ended)
    inputAssertEqual([videos, audio], expected)
  }

  func testSelectionAcknowledgementBypassesPendingVideoDelivery() async throws {
    let worker = MediaWorker()
    let result = expectation(
      description: "selection applied while video delivery is unacknowledged")
    let selectionTask = Task {
      for await event in worker.events.selections {
        if case .audioSelection(let value, _) = event, value.requestRevision == 1 {
          inputAssertEqual(value.availability, .disabled)
          result.fulfill()
        }
        worker.events.selections.acknowledge()
      }
    }
    defer {
      selectionTask.cancel()
      worker.cancel()
    }
    worker.start(
      source: try PreparedSource(
        PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts")))),
      purpose: .prepare, service: .automatic, generation: 1)
    var iterator = worker.events.makeAsyncIterator()
    var source: PlaybackSourceID?
    var heldVideo: OwnedMedia?
    while let event = await iterator.next() {
      if case .catalog(let catalog, _) = event { source = catalog.sourceID }
      if case .media(let media, _) = event, media.kind == .video {
        heldVideo = media
        break
      }
      worker.events.acknowledgeUnstaged(event)
    }
    let held = try XCTUnwrap(heldVideo)
    let pts = CMSampleBufferGetPresentationTimeStamp(held.sample)
    worker.selectAudio(
      AudioSelectionCommand(
        sourceID: try XCTUnwrap(source), requestRevision: 1,
        target: .disabled, dualMono: .default, position: .invalid))
    await fulfillment(of: [result], timeout: 1)
    inputAssertEqual(CMSampleBufferGetPresentationTimeStamp(held.sample), pts)
    XCTAssertNotNil(CMSampleBufferGetImageBuffer(held.sample))
    held.releaseStaging()
    worker.events.acknowledge()
    worker.cancel()
    await worker.join()
  }

  private func waitApplied(_ session: PlaybackSession, revision: UInt64) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.audioSelectionSnapshot.appliedRevision != revision,
      ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertEqual(await session.audioSelectionSnapshot.appliedRevision, revision)
  }
}

private actor SelectionSourceBox {
  private var source: PlaybackSourceID?
  private var applied: UInt64 = 0
  func setApplied(_ value: UInt64) { applied = value }
  func getApplied() -> UInt64 { applied }
  func set(_ value: PlaybackSourceID) { source = value }
  func get() -> PlaybackSourceID? { source }
}
