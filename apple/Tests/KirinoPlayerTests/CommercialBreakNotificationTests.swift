// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private actor BreakEvents {
  var values: [CommercialBreakSuspected] = []
  func add(_ value: CommercialBreakSuspected) { values.append(value) }
}
private final class NotificationWorkers: @unchecked Sendable {
  private let lock = NSLock()
  private var workers: [FakeMediaWorker]
  init(_ workers: [FakeMediaWorker]) { self.workers = workers }
  func next() -> FakeMediaWorker { lock.withLock { workers.removeFirst() } }
}
private final class NotificationClockHold: @unchecked Sendable {
  private let lock = NSLock()
  private let semaphore = DispatchSemaphore(value: 0)
  private var entered = false
  var hasEntered: Bool { lock.withLock { entered } }
  func blockOnce() {
    let shouldWait = lock.withLock {
      let first = !entered
      entered = true
      return first
    }
    if shouldWait { semaphore.wait() }
  }
  func release() { semaphore.signal() }
}
final class CommercialBreakNotificationTests: XCTestCase, @unchecked Sendable {
  private struct Rig {
    let session: PlaybackSession
    let backend: FakeOutput
    let detector: CommercialDetector
    let scope: KirinoCommercialScope
    let events: BreakEvents
    let sourceID: PlaybackSourceID
  }
  private func rig(enabled: Bool = true, finite: Bool = true, holdSelection: Bool = false)
    async throws -> Rig
  {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let worker = FakeMediaWorker(kinds: [.audio], finite: finite, seekable: finite)
    worker.automaticallyAcknowledgeSelection = !holdSelection
    let landing = OwnedMedia(
      sample: try SyntheticSamples.audio(at: CMTime(value: 15, timescale: 1)),
      kind: .audio, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    let workers = NotificationWorkers([
      worker, FakeMediaWorker(kinds: [.audio], firstMedia: landing),
    ])
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { workers.next() })
    let events = BreakEvents()
    let stream = await session.events()
    let collector = Task {
      for await event in stream {
        if case .commercialSkip(.breakSuspected(let value)) = event { await events.add(value) }
      }
    }
    addTeardownBlock {
      collector.cancel()
      await session.stop()
    }
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let c = catalog.capabilities
    _ = await session.receive(
      .capabilities(
        InputCapabilitySnapshot(
          sourceID: c.sourceID, revision: c.revision + 1, finite: finite, reopenable: c.reopenable,
          byteLength: c.byteLength, byteSeek: c.byteSeek, timeSeek: c.timeSeek,
          commercialSkip: finite ? .available : .unavailable, knownTimeRange: c.knownTimeRange,
          identityEvidence: c.identityEvidence, evidence: c.evidence, recordingTime: c.recordingTime
        ),
        generation: await session.generation))
    try await session.setCommercialSkip(.init(notifyBreakStarts: enabled))
    let generation = await session.generation
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(frames: 40 * 48000), kind: .audio,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await session.receive(.media(audio, generation: generation))
    try await session.play()
    let detector = try XCTUnwrap(session.commercialDetector)
    let scope = KirinoCommercialScope(generation: generation, native_epoch: 0, audio_revision: 0)
    return Rig(
      session: session, backend: backend, detector: detector, scope: scope, events: events,
      sourceID: c.sourceID)
  }
  private func feed(_ rig: Rig, start: Double = 0, scope: KirinoCommercialScope? = nil) {
    let rate: Int32 = 48000
    let count = 480
    for frame in 0..<3500 {
      let at = start + Double(frame) / 100
      let silent = frame >= 3100 && frame < 3150
      var pcm = [Float](repeating: 0, count: count * 2)
      for n in 0..<count {
        pcm[2 * n] = silent ? 0 : 0.25
        pcm[2 * n + 1] = silent ? 0 : 0.1
      }
      pcm.withUnsafeBytes { bytes in
        var plane = KirinoPlaneView(
          data: bytes.bindMemory(to: UInt8.self).baseAddress, size: bytes.count, stride: 0)
        withUnsafePointer(to: &plane) { planes in
          var view = KirinoFrameView()
          view.kind = KIRINO_MEDIA_AUDIO
          view.pts = .init(
            value: Int64((at * 1e6).rounded()), timescale: 1_000_000, epoch: 0, valid: true)
          view.sample_rate = rate
          view.channels = 2
          view.sample_count = Int32(count)
          view.sample_format = KIRINO_SAMPLE_F32
          view.planes = planes
          view.plane_count = 1
          kirino_commercial_detector_feed_audio_scoped(
            rig.detector.native, &view, scope ?? rig.scope)
        }
      }
    }
  }
  private func pump(_ rig: Rig, at seconds: Double) async throws {
    await OutputActor.run {
      rig.backend.currentTime = CMTime(seconds: seconds, preferredTimescale: 1_000_000)
    }
    _ = await rig.session.pump()
    try await Task.sleep(for: .milliseconds(30))
  }
  func testDecodeAheadWaitsForPlaybackClockAndDoesNotSeek() async throws {
    let rig = try await rig()
    feed(rig)
    inputAssertEqual(await rig.session.state, .playing)
    inputAssertEqual(await rig.backend.rate, 1)
    let epoch = await rig.session.epoch
    try await pump(rig, at: 33.999999)
    inputAssertEqual(await rig.events.values.count, 0)
    try await pump(rig, at: 34)
    let values = await rig.events.values
    XCTAssertEqual(values.count, 1)
    XCTAssertEqual(values.first?.start.cmTime.seconds, 31)
    XCTAssertEqual(values.first?.decision.cmTime.seconds, 34)
    inputAssertEqual(await rig.session.epoch, epoch)
    inputAssertEqual(await rig.backend.currentTime.seconds, 34)
    try await pump(rig, at: 34.1)
    inputAssertEqual(await rig.events.values.count, 1)
  }
  func testDefaultOffAndLiveDoNotDeliver() async throws {
    XCTAssertFalse(CommercialSkipConfiguration().notifyBreakStarts)
    for finite in [true, false] {
      let rig = try await rig(enabled: !finite, finite: finite)
      feed(rig)
      try await pump(rig, at: 34)
      inputAssertEqual(await rig.events.values.count, 0)
    }
  }
  func testPauseAndNonUnitRateDoNotDeliver() async throws {
    for paused in [true, false] {
      let rig = try await rig()
      feed(rig)
      if paused { await rig.session.pause() } else { try await rig.session.setRate(2) }
      try await pump(rig, at: 34)
      inputAssertEqual(await rig.events.values.count, 0)
    }
  }
  func testToggleDiscardsQueuedDetections() async throws {
    let rig = try await rig()
    feed(rig)
    try await rig.session.setCommercialSkip(.init(notifyBreakStarts: false))
    try await rig.session.setCommercialSkip(.init(notifyBreakStarts: true))
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 0)
  }
  func testReturningToUnitRateDiscardsOlderDetections() async throws {
    let rig = try await rig()
    feed(rig)
    try await rig.session.setRate(2)
    try await rig.session.setRate(1)
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 0)
  }
  func testUnchangedAudioSelectionAcceptsItsActualRevision() async throws {
    let rig = try await rig(holdSelection: true)
    feed(rig)
    try await rig.session.selectAudio(.automatic)
    _ = await rig.session.receive(
      .audioSelection(
        TrackSelectionResult(
          sourceID: rig.sourceID, requestRevision: 1, appliedRevision: 1,
          outputRevision: 0, appliedTrack: .fixture(100), availability: .available, reason: nil),
        generation: rig.scope.generation))
    let audio = OwnedMedia(
      sample: try SyntheticSamples.audio(frames: 40 * 48000), kind: .audio,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 1024)
    _ = await rig.session.receive(.media(audio, generation: rig.scope.generation))
    feed(rig)
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 1)
  }
  func testSeekDiscardsCandidatesAndRejectsOldWorkerPCM() async throws {
    let rig = try await rig()
    feed(rig)
    _ = try await rig.session.seek(toElapsed: .init(value: 15, timescale: 1), mode: .exact)
    feed(rig)
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 0)
  }
  func testDisableWhileAwaitingOutputClockCannotPublishQueuedDetection() async throws {
    let rig = try await rig()
    feed(rig)
    let hold = NotificationClockHold()
    await OutputActor.run {
      rig.backend.currentTime = CMTime(value: 34, timescale: 1)
      rig.backend.onCurrentTime = { hold.blockOnce() }
    }
    defer { hold.release() }
    let pumping = Task { await rig.session.pump() }
    let deadline = ContinuousClock.now + .seconds(2)
    while !hold.hasEntered && ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertTrue(hold.hasEntered)
    try await rig.session.setCommercialSkip(.init(notifyBreakStarts: false))
    hold.release()
    _ = await pumping.value
    await OutputActor.run { rig.backend.onCurrentTime = nil }
    try await Task.sleep(for: .milliseconds(30))
    inputAssertEqual(await rig.events.values.count, 0)
  }
  func testSelectedStereoTransportStreamFeedsProductionClassifier() async throws {
    let url = try CommercialFixtures.transportStream("commercial-grid-stereo")
    let metadata =
      try JSONSerialization.jsonObject(
        with: Data(contentsOf: url.deletingPathExtension().appendingPathExtension("json")))
      as! [String: Any]
    let center = (metadata["silence_centers_us"] as! [Int64])[0]
    let detector = try XCTUnwrap(CommercialDetector())
    detector.configureNotifications(enabled: true, generation: 91)
    let worker = MediaWorker()
    worker.configureCommercialDetector(detector)
    let selections = worker.events.consumeSelectionResults()
    defer {
      selections.cancel()
      worker.cancel()
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(url))), purpose: .prepare,
      service: .automatic, generation: 91)
    var scope: KirinoCommercialScope?
    for await event in worker.events {
      if case .catalog(let catalog, _) = event {
        worker.selectVideo(
          VideoSelectionCommand(
            AudioSelectionCommand(
              sourceID: catalog.sourceID,
              requestRevision: 1, target: .disabled, dualMono: .default, position: .invalid)))
      }
      if case .media(let media, _) = event, media.kind == .audio {
        scope = .init(
          generation: 91, native_epoch: media.nativeEpoch, audio_revision: media.audioRevision)
      }
      worker.events.acknowledgeUnstaged(event)
      if case .ended = event { break }
      if case .failed(let failure, _, _, _) = event {
        XCTFail("worker failed \(failure)")
        break
      }
    }
    worker.cancel()
    await worker.join()
    let actual = try XCTUnwrap(scope)
    let early = detector.takeBreaks(
      at: center + 2_000_000, generation: actual.generation,
      nativeEpoch: actual.native_epoch, audioRevision: actual.audio_revision)
    XCTAssertEqual(early.count, 0)
    let values = detector.takeBreaks(
      at: center + 3_000_000, generation: actual.generation,
      nativeEpoch: actual.native_epoch, audioRevision: actual.audio_revision)
    XCTAssertEqual(values.count, 1)
    XCTAssertEqual(
      try XCTUnwrap(values.first).start.cmTime.seconds, Double(center) / 1e6 - 0.5, accuracy: 0.06)
    XCTAssertEqual(
      try XCTUnwrap(values.first).decision.cmTime.seconds, Double(center) / 1e6 + 2.6,
      accuracy: 0.06)
  }
  func testOldGenerationAndAudioRevisionDoNotDeliver() async throws {
    let rig = try await rig()
    var old = rig.scope
    old.generation &-= 1
    feed(rig, scope: old)
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 0)
    try await pump(rig, at: 0)
    feed(rig)
    try await rig.session.selectAudio(.disabled)
    try await pump(rig, at: 34)
    inputAssertEqual(await rig.events.values.count, 0)
  }
}
