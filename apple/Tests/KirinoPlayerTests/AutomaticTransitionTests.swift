// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import XCTest

@testable import KirinoPlayer

final class AutomaticTransitionTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func setup() async throws -> (
    PlaybackSession, FakeOutput, FakeMediaWorker, PlaybackCatalog, UInt64
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker()
    worker.automaticallyAcknowledgeSelection = false
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: PlaybackLimits().withoutPeriodicPump(),
      workerFactory: { worker })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    try await session.selectAudio(.automatic)
    try await session.selectVideo(.automatic)
    await selection(session, catalog: catalog, generation: generation, revision: 1)
    return (session, backend, worker, catalog, generation)
  }

  private func selection(
    _ session: PlaybackSession, catalog: PlaybackCatalog, generation: UInt64,
    revision: UInt64, audio: PlaybackTrackID? = .fixture(101),
    video: PlaybackTrackID? = .fixture(100)
  ) async {
    for kind: PlaybackTrack.Kind in [.audio, .video] {
      let track = kind == .audio ? audio : video
      let result = TrackSelectionResult(
        sourceID: catalog.sourceID, requestRevision: revision, appliedRevision: revision,
        outputRevision: revision, appliedTrack: track,
        availability: track == nil ? .unavailable : .available,
        reason: track == nil ? .trackMissing : nil)
      _ = await session.receive(
        kind == .audio
          ? .audioSelection(result, generation: generation)
          : .videoSelection(result, generation: generation))
    }
  }

  private func successor(_ catalog: PlaybackCatalog, audio: Bool = true) -> PlaybackCatalog {
    PlaybackCatalog(
      serviceID: catalog.serviceID,
      tracks: [.init(id: .fixture(200), kind: .video, codec: .unknown)]
        + (audio ? [.init(id: .fixture(201), kind: .audio, codec: .unknown)] : []),
      capabilities: catalog.capabilities, revision: catalog.revision + 1)
  }

  private func media(
    _ kind: PlaybackTrack.Kind, at seconds: Int64, track: Int,
    revision: UInt64 = 1, sampleRate: Double = 48000,
    sourceID: PlaybackSourceID? = nil, staging: MediaReservation? = nil
  ) throws -> OwnedMedia {
    let pts = CMTime(value: seconds, timescale: 1)
    var sample =
      try kind == .audio
      ? SyntheticSamples.audio(at: pts) : SyntheticSamples.video(at: pts)
    if kind == .audio, sampleRate != 48000 {
      let original = try XCTUnwrap(CMSampleBufferGetFormatDescription(sample))
      var asbd = try XCTUnwrap(CMAudioFormatDescriptionGetStreamBasicDescription(original))
        .pointee
      asbd.mSampleRate = sampleRate
      var format: CMAudioFormatDescription?
      XCTAssertEqual(
        CMAudioFormatDescriptionCreate(
          allocator: kCFAllocatorDefault, asbd: &asbd, layoutSize: 0, layout: nil,
          magicCookieSize: 0, magicCookie: nil, extensions: nil,
          formatDescriptionOut: &format), noErr)
      var replacement: CMSampleBuffer?
      XCTAssertEqual(
        CMAudioSampleBufferCreateReadyWithPacketDescriptions(
          allocator: kCFAllocatorDefault,
          dataBuffer: try XCTUnwrap(CMSampleBufferGetDataBuffer(sample)),
          formatDescription: try XCTUnwrap(format),
          sampleCount: CMSampleBufferGetNumSamples(sample), presentationTimeStamp: pts,
          packetDescriptions: nil, sampleBufferOut: &replacement), noErr)
      sample = try XCTUnwrap(replacement)
    }
    return OwnedMedia(
      sample: sample, kind: kind,
      trackID: sourceID.map { PlaybackTrackID(sourceID: $0, value: UInt64(track)) }
        ?? .fixture(track), nativeEpoch: 0, formatID: 1, bytes: 19200,
      audioRevision: revision, videoRevision: revision, staging: staging)
  }

  @OutputActor private func offer(
    _ session: PlaybackSession, generation: UInt64, at seconds: Int64,
    successor: Bool = false, revision: UInt64 = 1
  ) async throws {
    for kind: PlaybackTrack.Kind in [.audio, .video] {
      _ = await session.receive(
        .media(
          try media(
            kind, at: seconds,
            track: (kind == .audio ? 101 : 100) + (successor ? 100 : 0),
            revision: revision), generation: generation))
    }
  }

  @OutputActor func testAutomaticCatalogSwitchPreservesPendingRetiredAndSuccessorMedia()
    async throws
  {
    let (session, backend, worker, catalog, generation) = try await setup()
    try await offer(session, generation: generation, at: 1)
    try await session.play()
    try await offer(session, generation: generation, at: 2)
    backend.audioResult = .backpressure
    backend.videoResult = .backpressure
    try await offer(session, generation: generation, at: 3)
    let audioFlushes = backend.audioFlushCount
    let videoFlushes = backend.physicalFlushCount
    let next = successor(catalog)
    _ = await session.receive(.catalog(next, generation: generation))
    await selection(
      session, catalog: next, generation: generation, revision: 1,
      audio: .fixture(201), video: .fixture(200))
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.physicalFlushCount, videoFlushes)
    XCTAssertEqual(backend.rate, 1)
    for seconds: Int64 in [4, 5] {
      for kind: PlaybackTrack.Kind in [.audio, .video] {
        let key = MediaDeliveryKey(
          generation: generation, epoch: 0, revision: 1,
          sequence: UInt64(seconds * 2 + (kind == .audio ? 0 : 1)), kind: kind)
        let reservation = try XCTUnwrap(
          worker.events.admission.reserve(
            key, bytes: 19200, presentationTime: .invalid, duration: .invalid))
        _ = await session.receive(
          .media(
            try media(
              kind, at: seconds,
              track: (kind == .audio ? 101 : 100) + (seconds == 5 ? 100 : 0),
              staging: reservation), generation: generation))
      }
    }
    XCTAssertEqual(worker.events.admission.bytes, 4 * 19200)
    backend.audioResult = .accepted
    backend.videoResult = .accepted
    // A renderer that refused audio is not asked again until `audioRefusalPause` has passed.
    let deadline = ContinuousClock.now + .seconds(1)
    while worker.events.admission.bytes != 0, ContinuousClock.now < deadline {
      _ = await session.pump()
      try await Task.sleep(for: .milliseconds(1))
    }
    let expected = (1...5).map { CMTime(value: Int64($0), timescale: 1) }
    XCTAssertEqual(backend.audioPTS, expected)
    XCTAssertEqual(backend.videoPTS, expected)
    XCTAssertEqual(worker.events.admission.bytes, 0)
    inputAssertEqual(await session.state, .playing)
    await session.stop()
  }

  @OutputActor func testUnavailableSuccessorDoesNotInvalidateRetiredAudio() async throws {
    let (session, backend, _, catalog, generation) = try await setup()
    try await offer(session, generation: generation, at: 1)
    try await session.play()
    backend.audioResult = .backpressure
    _ = await session.receive(
      .media(try media(.audio, at: 2, track: 101), generation: generation))
    let audioFlushes = backend.audioFlushCount
    let next = successor(catalog, audio: false)
    _ = await session.receive(.catalog(next, generation: generation))
    await selection(
      session, catalog: next, generation: generation, revision: 1,
      audio: nil, video: .fixture(200))
    inputAssertEqual(await session.audioSelectionSnapshot.availability, .unavailable)
    inputAssertEqual(await session.audioSelectionSnapshot.appliedTrack, nil)
    _ = await session.receive(
      .media(try media(.audio, at: 3, track: 101), generation: generation))
    backend.audioResult = .accepted
    _ = await session.pump()
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.audioPTS, [1, 2, 3].map { CMTime(value: $0, timescale: 1) })
    XCTAssertEqual(backend.rate, 1)
    await session.stop()
  }

  @OutputActor func testExplicitControlRejectsBothEarlierTracksAndForeignSource() async throws {
    let (session, backend, _, catalog, generation) = try await setup()
    try await offer(session, generation: generation, at: 1)
    try await session.play()
    let next = successor(catalog)
    _ = await session.receive(.catalog(next, generation: generation))
    await selection(
      session, catalog: next, generation: generation, revision: 1,
      audio: .fixture(201), video: .fixture(200))
    backend.audioResult = .backpressure
    _ = await session.receive(
      .media(try media(.audio, at: 2, track: 101), generation: generation))
    try await session.selectAudio(.automatic)
    let applied = TrackSelectionResult(
      sourceID: catalog.sourceID, requestRevision: 2, appliedRevision: 2,
      outputRevision: 2, appliedTrack: .fixture(201), availability: .available, reason: nil)
    _ = await session.receive(.audioSelection(applied, generation: generation))
    backend.audioResult = .accepted
    for track in [101, 201] {
      _ = await session.receive(
        .media(try media(.audio, at: 3, track: track), generation: generation))
    }
    _ = await session.receive(
      .media(
        try media(
          .audio, at: 4, track: 201, revision: 2,
          sourceID: PlaybackSourceID(value: 999)), generation: generation))
    _ = await session.receive(
      .media(try media(.audio, at: 5, track: 201, revision: 2), generation: generation))
    XCTAssertEqual(backend.audioPTS, [1, 5].map { CMTime(value: $0, timescale: 1) })
    await session.stop()
  }

  @OutputActor func testRouteRecoveryReplaysOldAndNewAudioFormatsInOrder() async throws {
    let (session, backend, _, catalog, generation) = try await setup()
    try await offer(session, generation: generation, at: 1)
    try await session.play()
    _ = await session.receive(
      .media(try media(.audio, at: 2, track: 101), generation: generation))
    let next = successor(catalog)
    _ = await session.receive(.catalog(next, generation: generation))
    await selection(
      session, catalog: next, generation: generation, revision: 1,
      audio: .fixture(201), video: .fixture(200))
    _ = await session.receive(
      .media(
        try media(.audio, at: 3, track: 201, sampleRate: 24000), generation: generation))
    XCTAssertEqual(backend.audioPTS, [1, 2, 3].map { CMTime(value: $0, timescale: 1) })
    await session.pause()
    let before = await session.outputEventCount
    backend.onEvent?(.routeChanged)
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.outputEventCount == before, ContinuousClock.now < deadline {
      await Task.yield()
    }
    try await session.play()
    let replayDeadline = ContinuousClock.now + .seconds(1)
    while backend.audioPTS.count < 6, ContinuousClock.now < replayDeadline {
      await Task.yield()
    }
    XCTAssertEqual(backend.audioPTS, [1, 2, 3, 1, 2, 3].map { CMTime(value: $0, timescale: 1) })
    await session.stop()
  }
}
