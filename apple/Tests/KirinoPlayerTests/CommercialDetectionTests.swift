// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private final class Locked<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var value: Value
  init(_ value: Value) { self.value = value }
  func withLock<R>(_ body: (inout Value) -> R) -> R {
    lock.lock()
    defer { lock.unlock() }
    return body(&value)
  }
}

final class CommercialDetectionTests: XCTestCase, @unchecked Sendable {
  private struct Fixture: Decodable {
    let silenceCentersMicroseconds: [Int64]
    let offGridSilenceMicroseconds: [Int64]
    let firstAudioPTSTicks: Int64

    private enum CodingKeys: String, CodingKey {
      case silenceCentersMicroseconds = "silence_centers_us"
      case offGridSilenceMicroseconds = "off_grid_silence_us"
      case firstAudioPTSTicks = "first_audio_pts_ticks"
    }
  }
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private var transportStream: URL {
    root.appendingPathComponent(".local/build/commercial-grid.ts")
  }
  private func gridFixture() throws -> Fixture {
    let json = root.appendingPathComponent(".local/build/commercial-grid.json")
    guard FileManager.default.fileExists(atPath: transportStream.path),
      FileManager.default.fileExists(atPath: json.path)
    else { throw XCTSkip("commercial-grid fixture missing") }
    return try JSONDecoder().decode(Fixture.self, from: Data(contentsOf: json))
  }
  /// Feeds one mono 48 kHz frame of silence or tone at a media time.
  private func feed(_ detector: CommercialDetector, silent: Bool, at pts: Int64, duration: Int64) {
    let rate: Int32 = 48000
    let count = Int(duration * Int64(rate) / 1_000_000)
    let samples = [Float](repeating: silent ? 0 : 0.5, count: count)
    samples.withUnsafeBytes { raw in
      var plane = KirinoPlaneView(
        data: raw.bindMemory(to: UInt8.self).baseAddress, size: raw.count, stride: 0)
      withUnsafePointer(to: &plane) { planes in
        var view = KirinoFrameView()
        view.kind = KIRINO_MEDIA_AUDIO
        view.pts = KirinoTime(value: pts, timescale: 1_000_000, epoch: 0, valid: true)
        view.sample_rate = rate
        view.channels = 1
        view.sample_count = Int32(count)
        view.sample_format = KIRINO_SAMPLE_F32
        view.planes = planes
        view.plane_count = 1
        kirino_commercial_detector_feed_audio(detector.native, &view)
      }
    }
  }
  /// A silence that has ended: 400 ms quiet at `at`, then tone. Its center is at + 200 ms.
  private func feedSilence(_ detector: CommercialDetector, at: Int64) {
    feed(detector, silent: true, at: at, duration: 400_000)
    feed(detector, silent: false, at: at + 400_000, duration: 100_000)
  }
  private func fakeSession(_ workers: [FakeMediaWorker]) async throws
    -> (PlaybackSession, PlaybackCatalog, CommercialDetector)
  {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let output = await AppleOutput(backend: backend)
    let queue = Locked(workers)
    let session = PlaybackSession(
      output: output, workerFactory: { queue.withLock { $0.removeFirst() } })
    addTeardownBlock { await session.stop() }
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    return (session, catalog, try XCTUnwrap(session.commercialDetector))
  }
  private func mediaSeconds(_ session: PlaybackSession) async -> Double {
    await session.position().mediaTime.cmTime.seconds
  }

  func testPlaybackRecordsTheBreakSilences() async throws {
    let fixture = try gridFixture()
    let detector = try XCTUnwrap(CommercialDetector())
    let worker = MediaWorker()
    worker.configureCommercialDetector(detector)
    let selections = worker.events.consumeSelectionResults()
    defer {
      selections.cancel()
      worker.cancel()
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(transportStream))), purpose: .prepare,
      service: .automatic, generation: 1)
    for await event in worker.events {
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event { break }
      if case .failed(let failure, _, _, _) = event {
        XCTFail("worker failed \(failure)")
        break
      }
    }
    worker.cancel()
    await worker.join()
    let offGrid =
      (fixture.offGridSilenceMicroseconds[0] + fixture.offGridSilenceMicroseconds[1]) / 2
    for center in fixture.silenceCentersMicroseconds + [offGrid] {
      let near = detector.anchors(before: center + 1_000_000).filter {
        abs($0 - center) < 1_000_000
      }
      XCTAssertEqual(near.count, 1, "silence at \(center): \(near)")
      XCTAssertLessThanOrEqual(abs((near.first ?? .max) - center), 50_000)
    }
  }

  func testSeekKeepsAnchorsAndStartsANewRange() async throws {
    let (session, catalog, detector) = try await fakeSession([
      FakeMediaWorker(kinds: [.video]),
      FakeMediaWorker(
        kinds: [.video], firstMedia: try FrozenPresentationTests.frame(value: 100, pts: 17)),
    ])
    // A silence that ended, and one still open when the seek arrives.
    feedSilence(detector, at: 30_000_000)
    feed(detector, silent: true, at: 60_000_000, duration: 500_000)
    var time = KirinoRecordingTimeInfo()
    time.source.value = catalog.sourceID.value
    time.duration = .init(value: 200, timescale: 1, epoch: 0, valid: true)
    time.confidence = KIRINO_DURATION_ESTIMATED
    let c = catalog.capabilities
    let capabilities = InputCapabilitySnapshot(
      sourceID: c.sourceID, revision: c.revision + 1, finite: true, reopenable: true,
      byteLength: 10000, byteSeek: .available, timeSeek: .unavailable, knownTimeRange: nil,
      identityEvidence: c.identityEvidence, evidence: c.evidence,
      recordingTime: RecordingTimeInformation(time))
    _ = await session.receive(.capabilities(capabilities, generation: await session.generation))
    _ = try await session.seek(toElapsed: .init(value: 15, timescale: 1), mode: .approximate)
    // Audio resumes elsewhere. Linking across the seek would close the open silence.
    feed(detector, silent: false, at: 100_000_000, duration: 100_000)
    let anchors = detector.anchors(before: 70_000_000)
    XCTAssertEqual(anchors.count, 1, "\(anchors)")
    XCTAssertLessThanOrEqual(abs((anchors.first ?? .max) - 30_200_000), 5000)
  }

  func testServiceChangeClearsAnchors() async throws {
    let (session, catalog, detector) = try await fakeSession([FakeMediaWorker(kinds: [.audio])])
    feedSilence(detector, at: 30_000_000)
    let generation = await session.generation
    _ = await session.receive(.catalog(catalog, generation: generation))
    XCTAssertEqual(detector.anchors(before: 70_000_000).count, 1)
    let changed = PlaybackCatalog(
      serviceID: PlaybackServiceID(sourceID: catalog.sourceID, value: catalog.serviceID.value + 1),
      tracks: catalog.tracks, capabilities: catalog.capabilities,
      tsServiceID: catalog.tsServiceID, mmtService: catalog.mmtService,
      revision: catalog.revision + 1,
      observation: catalog.observation)
    _ = await session.receive(.catalog(changed, generation: generation))
    XCTAssertEqual(detector.anchors(before: 70_000_000), [])
  }

  func testAudioTrackChangeAndNewTimelineClearAnchors() async throws {
    let worker = FakeMediaWorker(kinds: [.audio])
    let (session, catalog, detector) = try await fakeSession([worker])
    let generation = await session.generation
    let revision = try XCTUnwrap(worker.latestAudioSelection).requestRevision
    let track = try XCTUnwrap(catalog.tracks.first { $0.kind == .audio }).id
    let other = PlaybackTrackID(sourceID: track.sourceID, value: track.value + 1)
    func applied(_ id: PlaybackTrackID) -> WorkerEvent {
      .audioSelection(
        TrackSelectionResult(
          sourceID: catalog.sourceID, requestRevision: revision, appliedRevision: revision,
          outputRevision: revision, appliedTrack: id, availability: .available, reason: nil),
        generation: generation)
    }
    feedSilence(detector, at: 30_000_000)
    _ = await session.receive(applied(track))
    XCTAssertEqual(detector.anchors(before: 70_000_000).count, 1)
    _ = await session.receive(applied(other))
    XCTAssertEqual(detector.anchors(before: 70_000_000), [])

    feedSilence(detector, at: 30_000_000)
    func progress(_ epoch: UInt64) -> WorkerEvent {
      .progress(
        WorkerProgress(
          epoch: epoch, audioDrained: false, videoDrained: false, inputBytes: 0,
          audioRevision: revision,
          videoRevision: 0, videoOverflows: 0,
          epochStart: PlaybackTime(value: 0, timescale: 1, epoch: epoch)),
        generation: generation)
    }
    _ = await session.receive(progress(1))
    XCTAssertEqual(detector.anchors(before: 70_000_000).count, 1)
    _ = await session.receive(progress(2))
    XCTAssertEqual(detector.anchors(before: 70_000_000), [])
  }

  func testPrerollDoesNotRecordASilenceTwice() async throws {
    let fixture = try gridFixture()
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    addTeardownBlock { await session.stop() }
    _ = try await session.prepare(PlaybackSourceContext(.file(transportStream)))
    let detector = try XCTUnwrap(session.commercialDetector)
    let origin = Double(fixture.firstAudioPTSTicks) / 90000
    let center = fixture.silenceCentersMicroseconds[0]
    let centerSeconds = Double(center) / 1_000_000
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    func playPast(_ seconds: Double) async throws {
      let deadline = ContinuousClock.now + .seconds(15)
      while await mediaSeconds(session) < seconds, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(50))
      }
      let position = await mediaSeconds(session)
      XCTAssertGreaterThanOrEqual(position, seconds)
    }
    func near() -> [Int64] {
      detector.anchors(before: center + 1_000_000).filter { abs($0 - center) < 900_000 }
    }

    _ = try await session.seek(toElapsed: .init(seconds: centerSeconds - origin - 2))
    try await session.play()
    try await playPast(centerSeconds + 1)
    XCTAssertEqual(near().count, 1, "\(near())")
    XCTAssertLessThanOrEqual(abs((near().first ?? .max) - center), 50_000)

    // Before the silence, on the pre-roll of a landing, and inside it.
    for offset in [-1.5, -0.4, 0] {
      _ = try await session.seek(toElapsed: .init(seconds: centerSeconds - origin + offset))
      try await playPast(centerSeconds + 1)
      XCTAssertEqual(near().count, 1, "landing \(offset): \(near())")
      XCTAssertLessThanOrEqual(abs((near().first ?? .max) - center), 50_000, "landing \(offset)")
    }
  }
}

extension PlaybackTime {
  fileprivate init(seconds: Double) {
    self.init(value: Int64(seconds * 90000), timescale: 90000, epoch: 0)
  }
}
