// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CryptoKit
import Foundation
import XCTest

@testable import KirinoPlayer

#if os(macOS)
  import AppKit
#endif

final class PlaybackAcceptanceTests: XCTestCase, @unchecked Sendable {
  @OutputActor func testMediaArrivingDuringPumpIsSuppliedBeforeReturning() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker(kinds: [.video])
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let first = OwnedMedia(
      sample: try SyntheticSamples.video(at: CMTime(value: 10, timescale: 1)), kind: .video,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288)
    let next = OwnedMedia(
      sample: try SyntheticSamples.video(at: CMTime(value: 11, timescale: 1)), kind: .video,
      trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288)
    _ = await session.receive(.media(first, generation: generation))
    backend.onRate = { rate in
      guard rate == 1 else { return }
      backend.onRate = nil
      let arrived = DispatchSemaphore(value: 0)
      Task.detached {
        _ = await session.receive(.media(next, generation: generation))
        arrived.signal()
      }
      inputAssertEqual(arrived.wait(timeout: .now() + 1), .success)
    }
    try await session.play()
    inputAssertEqual(
      backend.videoPTS, [CMTime(value: 10, timescale: 1), CMTime(value: 11, timescale: 1)])
    await session.stop()
  }

  #if os(macOS)
    @MainActor func testVisibleHTTPRecoveryWithinTwoSeconds() async throws {
      _ = NSApplication.shared
      let body = try Data(
        contentsOf: root.appendingPathComponent(".local/acceptance/baseline.ts"))
      let server = try HTTPFixtureServer(
        .delayed, body: body, initialBytes: (body.count / 188 / 2) * 188)
      defer { server.stop() }
      let surface = VideoSurface()
      let output = await OutputActor.run { AppleOutput(video: surface.renderer) }
      let worker = MediaWorker()
      defer { worker.cancel() }
      let session = PlaybackSession(output: output, workerFactory: { worker })
      await session.setMuted(true)
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 640, height: 360), styleMask: [.titled],
        backing: .buffered, defer: false)
      window.isReleasedWhenClosed = false
      defer { window.close() }
      let host = NSView(frame: window.contentView!.bounds)
      host.wantsLayer = true
      window.contentView = host
      surface.layer.frame = host.bounds
      host.layer?.addSublayer(surface.layer)
      window.title = "libkirino HTTP recovery acceptance"
      window.level = .floating
      window.orderFrontRegardless()
      _ = try await session.prepare(
        PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
      try await session.play()
      let starveDeadline = ContinuousClock.now + .seconds(6)
      while await session.state != .buffering && ContinuousClock.now < starveDeadline {
        try await Task.sleep(for: .milliseconds(10))
      }
      inputAssertEqual(await session.state, .buffering)
      XCTAssertGreaterThan(worker.waitingReaders, 0)
      let frozen = await session.observation()
      let oldVideo = frozen.displayedVideoPTS
      XCTAssertNotNil(oldVideo, "actual display surface was not identified")
      let released = ContinuousClock.now
      server.releaseDelayedBodies()
      var resumed: PlaybackObservation?
      let deadline = released + .seconds(2)
      while ContinuousClock.now < deadline {
        let observation = await session.observation()
        if let video = observation.displayedVideoPTS, let oldVideo,
          CMTimeCompare(video.cmTime, oldVideo.cmTime) > 0,
          observation.audioCoversClock,
          CMTimeCompare(observation.position.cmTime, frozen.position.cmTime) > 0
        {
          resumed = observation
          break
        }
        try await Task.sleep(for: .milliseconds(10))
      }
      let elapsed = released.duration(to: .now).components
      let seconds = Double(elapsed.seconds) + Double(elapsed.attoseconds) / 1e18
      XCTAssertNotNil(
        resumed, "new displayed video and supplied audio did not resume within 2s")
      if let resumed {
        inputAssertEqual(resumed.displayedWorkerGeneration, resumed.generation)
        inputAssertEqual(resumed.displayedNativeEpoch, resumed.nativeEpoch)
      }
      let report: [String: Any] = [
        "schema": 1, "recoverySeconds": seconds, "recovered": resumed != nil,
        "measurement":
          "displayed video surface and queued audio interval against advancing audio-clock",
        "physicalAudioLatency": "unverified",
      ]
      try JSONSerialization.data(
        withJSONObject: report, options: [.prettyPrinted, .sortedKeys]
      ).write(
        to: root.appendingPathComponent(".local/reports/p6-visible-http.json"))
      await session.stop()
    }
  #endif
  private struct Case: Decodable {
    let id: String
    let file: String
    let size: Int
    let sha256: String
    let progressAfterSeconds: Double?
  }
  private struct Manifest: Decodable { let cases: [Case] }
  private struct Frame: Codable {
    let kind: String
    let pts: Double
    let epoch: UInt64
    let format: UInt64
    let track: PlaybackTrackID
    let tsPID: Int32?
    let width: Int32
    let channels: UInt32
  }
  private struct Observation: Codable {
    var frames: [Frame] = []
    var diagnostics: [Int32] = []
    var ended = false
    var failure: String?
    var tsCatalogPIDs: [[Int32]] = []
    var codecs: [[String]] = []
    var videoMetadataVerified = true
    var metadataChecks = 0
    var captionClears = 0
    var captionBefore = false
    var captionAfter = false
  }
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private func entry(_ id: String) throws -> Case {
    let decoder = JSONDecoder()
    decoder.keyDecodingStrategy = .convertFromSnakeCase
    let manifest = try decoder.decode(
      Manifest.self,
      from: Data(contentsOf: root.appendingPathComponent(".local/acceptance/manifest.json")))
    return try XCTUnwrap(manifest.cases.first { $0.id == id })
  }
  private func collect(_ id: String) async throws -> Observation {
    let entry = try entry(id)
    let file = root.appendingPathComponent(".local/acceptance/\(entry.file)")
    let bytes = try Data(contentsOf: file, options: [.mappedIfSafe])
    inputAssertEqual(bytes.count, entry.size)
    inputAssertEqual(
      SHA256.hash(data: bytes).map { String(format: "%02x", $0) }.joined(), entry.sha256)
    let worker = MediaWorker()
    defer { worker.cancel() }
    let deadline = Task {
      try? await Task.sleep(for: .seconds(10))
      if !Task.isCancelled { worker.cancel() }
    }
    defer { deadline.cancel() }
    var result = Observation()
    var checkedEpochs: Set<UInt64> = []
    var timeline: CaptionTimeline?
    let topologyCase = [
      "pmt_caption", "pmt_add_audio", "pmt_remove_audio", "pmt_add_track",
      "pmt_unselected_first",
    ]
    .contains(id)
    let server = topologyCase ? try HTTPFixtureServer(.ignored, body: bytes) : nil
    defer { server?.stop() }
    let source: PlaybackSource =
      server.map { .http(HTTPRequest(url: $0.url, kind: .recording)) } ?? .file(file)
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(source)), purpose: .prepare,
      service: .automatic, generation: 1)
    var trackPIDs: [PlaybackTrackID: Int32] = [:]
    let selectionDrain = worker.events.consumeSelectionResults()
    defer { selectionDrain.cancel() }
    for await event in worker.events {
      switch event {
      case .seekPrepared: break
      case .progress, .capabilities, .audioSelection, .videoSelection: break
      case .catalog(let catalog, _):
        result.tsCatalogPIDs.append(
          catalog.tracks.compactMap { $0.transport.tsInformation.map { Int32($0.pid) } })
        for track in catalog.tracks {
          if let ts = track.transport.tsInformation { trackPIDs[track.id] = Int32(ts.pid) }
        }
        result.codecs.append(catalog.tracks.map { String(describing: $0.codec) })
        if id == "pmt_add_track",
          let track = catalog.tracks.first(where: { $0.transport.tsInformation?.pid == 0x102 })
        {
          worker.selectAudio(
            AudioSelectionCommand(
              sourceID: catalog.sourceID, requestRevision: 1,
              target: .specified(track.id), dualMono: .default, position: .invalid))
        }
      case .captions(let next, _):
        if timeline != nil, let next {
          let image = try await next.render(
            at: PlaybackTime(value: 2500, timescale: 1000))
          if image.regions.isEmpty { result.captionClears += 1 }
        }
        timeline = next
      case .media(let media, let generation):
        inputAssertEqual(generation, 1)
        let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(media.sample))
        let dimensions =
          media.kind == .video
          ? CMVideoFormatDescriptionGetDimensions(format) : CMVideoDimensions()
        if media.kind == .video, checkedEpochs.insert(media.nativeEpoch).inserted {
          result.metadataChecks += 1
          let buffer = try XCTUnwrap(CMSampleBufferGetImageBuffer(media.sample))
          let metadata =
            CVBufferCopyAttachment(
              buffer, "org.libkirino.presentation" as CFString, nil)
            as? [String: NSNumber]
          let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
          result.videoMetadataVerified =
            result.videoMetadataVerified
            && metadata?["workerGeneration"]?.uint64Value == generation
            && metadata?["nativeEpoch"]?.uint64Value == media.nativeEpoch
            && metadata?["value"]?.int64Value == pts.value
            && metadata?["scale"]?.int32Value == pts.timescale
        }
        let channels =
          media.kind == .audio
          ? CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee
            .mChannelsPerFrame
            ?? 0 : 0
        if id == "caption_si_crc", let timeline, media.kind == .video {
          let image = try await timeline.render(
            at: PlaybackTime(value: 1600, timescale: 1000))
          result.captionBefore = !image.regions.isEmpty
        }
        if id == "pmt_caption", let timeline, media.kind == .video {
          let seconds = CMTimeGetSeconds(
            CMSampleBufferGetPresentationTimeStamp(media.sample))
          if seconds > 1.5 && seconds < 1.6 {
            let image = try await timeline.render(
              at: PlaybackTime(value: 1600, timescale: 1000))
            result.captionBefore = !image.regions.isEmpty
          }
          if seconds > 3.5 && seconds < 3.6 {
            let image = try await timeline.render(
              at: PlaybackTime(value: 3600, timescale: 1000))
            result.captionAfter =
              !image.regions.isEmpty
              && Double(image.start.value) / Double(image.start.timescale) > 3
          }
        }
        result.frames.append(
          Frame(
            kind: media.kind == .video ? "video" : "audio",
            pts: CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(media.sample)),
            epoch: media.nativeEpoch, format: media.formatID, track: media.trackID,
            tsPID: trackPIDs[media.trackID],
            width: dimensions.width, channels: channels))
      case .diagnostic(let diagnostic, _): result.diagnostics.append(diagnostic.code)
      case .failed(let failure, _, _, _): result.failure = String(describing: failure)
      case .ended: result.ended = true
      }
      worker.events.acknowledgeUnstaged(event)
      if result.ended || result.failure != nil || result.frames.count >= 4096 { break }
    }
    worker.cancel()
    await worker.join()
    let directory = root.appendingPathComponent(".local/reports/p6-cases")
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(result).write(to: directory.appendingPathComponent("\(id).json"))
    XCTAssertNil(result.failure, "\(id) failed")
    XCTAssertTrue(result.ended, "\(id) did not reach finite EOF within bounds")
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" }.count, 0, id)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "audio" }.count, 0, id)
    XCTAssertTrue(result.videoMetadataVerified, "\(id) displayed-frame provenance missing")
    return result
  }

  func testDamagedPacketPESAACAndTailContinue() async throws {
    for id in [
      "baseline", "packet_loss", "pes_damage", "aac_damage", "byte_loss", "truncated_tail",
      "caption_si_crc",
    ] {
      let result = try await collect(id)
      let after = try entry(id).progressAfterSeconds ?? 3
      for kind in ["video", "audio"] {
        XCTAssertGreaterThan(
          result.frames.filter { $0.kind == kind && $0.pts > after }.count, 0,
          "\(id) \(kind) did not recover")
      }
      if id == "caption_si_crc" {
        XCTAssertFalse(
          result.diagnostics.contains(5), "caption CRC alone must not reject usable text")
        XCTAssertTrue(result.captionBefore, "CRC-damaged caption body must remain usable")
      }
    }
  }

  func testResolutionChangeDrainsAndResetsKD() async throws {
    let result = try await collect("resolution")
    XCTAssertGreaterThan(result.frames.filter { $0.width == 320 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.width == 640 && $0.pts > 2.25 }.count, 0)
  }

  func testPMTChangePreservesCompleteOldAndNewVideoFields() async throws {
    let result = try await collect("pmt")
    XCTAssertEqual(
      result.frames.filter { $0.kind == "video" && $0.tsPID == 0x100 }.count, 120,
      "old PMT video fields must drain before successor production")
    XCTAssertEqual(
      result.frames.filter { $0.kind == "video" && $0.tsPID == 0x200 }.count, 120,
      "new PMT video fields must remain complete")
    XCTAssertTrue(result.ended)
  }

  func testPMTChangeSelectsNewNativePIDs() async throws {
    let result = try await collect("pmt")
    for id: Int32 in [0x200, 0x201] {
      XCTAssertGreaterThan(
        result.frames.filter { $0.tsPID == id && $0.pts > 2.25 }.count, 0,
        "PMT PID \(id) lost")
    }
    XCTAssertTrue(
      result.tsCatalogPIDs.contains { $0.contains(0x200) && $0.contains(0x201) },
      "replacement catalog was not published")
    XCTAssertGreaterThan(
      result.tsCatalogPIDs.count, 1, "catalog change was not delivered after prepare")
  }

  func testPMTFirstUnselectedPacketRemainsOwned() async throws {
    let result = try await collect("pmt_unselected_first")
    XCTAssertTrue(result.tsCatalogPIDs.contains { $0.contains(0x102) })
    XCTAssertEqual(result.frames.filter { $0.kind == "video" }.count, 240)
    XCTAssertGreaterThan(result.frames.filter { $0.tsPID == 0x101 && $0.pts > 2.5 }.count, 0)
    XCTAssertFalse(result.frames.contains { $0.tsPID == 0x102 })
  }

  func testPMTCaptionPIDClearsOldAndDisplaysNewTimeline() async throws {
    let result = try await collect("pmt_caption")
    XCTAssertEqual(result.frames.filter { $0.kind == "video" }.count, 240)
    XCTAssertTrue(result.captionBefore, "initial indefinite caption missing")
    XCTAssertGreaterThan(result.captionClears, 0, "old caption store survived PID change")
    XCTAssertTrue(result.captionAfter, "new caption PID did not render")
    XCTAssertTrue(result.tsCatalogPIDs.contains { $0.contains(0x131) && !$0.contains(0x130) })
  }

  func testPMTAddsAudioAndPublishesAlternativeTrack() async throws {
    let added = try await collect("pmt_add_audio")
    XCTAssertFalse(added.tsCatalogPIDs.first!.contains(0x101))
    XCTAssertTrue(added.tsCatalogPIDs.contains { $0.contains(0x101) })
    XCTAssertGreaterThan(added.frames.filter { $0.kind == "audio" && $0.pts > 2.5 }.count, 0)
    let alternate = try await collect("pmt_add_track")
    XCTAssertTrue(
      alternate.tsCatalogPIDs.contains { $0.contains(0x102) }, "new selectable track missing")
    XCTAssertGreaterThan(alternate.frames.filter { $0.tsPID == 0x102 && $0.pts > 2.5 }.count, 0)
    for result in [added, alternate] {
      XCTAssertEqual(
        result.frames.filter { $0.kind == "video" }.count, 240,
        "unchanged video lost fields")
      XCTAssertEqual(Set(result.frames.map(\.epoch)), [0])
    }
    let removed = try await collect("pmt_remove_audio")
    XCTAssertFalse(
      removed.tsCatalogPIDs.last!.contains(0x101), "removed audio still advertised")
    XCTAssertGreaterThan(removed.frames.filter { $0.kind == "video" && $0.pts > 2.5 }.count, 0)
  }

  func testPMTCodecChangeWithSamePIDReplacesDecoder() async throws {
    let result = try await collect("pmt_codec")
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts < 1.5 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts > 2.5 }.count, 0)
    XCTAssertTrue(
      result.codecs.contains { $0.contains("h264") }, "replacement codec catalog missing")
  }

  @OutputActor func testSessionDiscontinuityAdvancesAllOutputEpochs() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    let worker = MediaWorker()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/acceptance/pts_backward.ts")))
    )
    let initialEpoch = await session.epoch
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    // The last frames can still be on their way to the output when reading ends.
    while !worker.hasReachedEnd || worker.events.admission.bytes != 0,
      ContinuousClock.now < deadline
    { await Task.yield() }
    inputAssertTrue(worker.hasReachedEnd)
    inputAssertEqual(worker.events.admission.bytes, 0)
    let epoch = await session.epoch
    XCTAssertGreaterThan(epoch, initialEpoch)
    inputAssertEqual(output.videoEpoch, epoch)
    inputAssertEqual(output.audioEpoch, epoch)
    let delivered = await session.deliveredVideoFrames
    XCTAssertGreaterThan(delivered, 0)
    let observation = await session.observation()
    inputAssertEqual(observation.videoFrames, delivered)
    inputAssertEqual(observation.epoch, epoch)
    inputAssertEqual(observation.state, .playing)
    let videoCount = backend.videoPTS.count
    let stale = OwnedMedia(
      sample: try SyntheticSamples.video(at: .zero), kind: .video, trackID: .fixture(256),
      nativeEpoch: 0,
      formatID: 1, bytes: 12288)
    _ = await session.receive(.media(stale, generation: await session.generation))
    inputAssertEqual(backend.videoPTS.count, videoCount)
    inputAssertTrue(await session.peakPendingBytes <= 64 * 1024 * 1024)
    inputAssertTrue(await session.peakRetainedOutputBytes <= 64 * 1024 * 1024)
    await session.stop()
  }

  @OutputActor func testHTTPStallResumesReceivedContinuationAndDrainsLiveEnd() async throws {
    let body = try Data(
      contentsOf: root.appendingPathComponent(".local/acceptance/baseline.ts"))
    let prefix = (body.count / 188 / 2) * 188
    let server = try HTTPFixtureServer(.delayed, body: body, initialBytes: prefix)
    defer { server.stop() }
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: server.url, kind: .live))))
    try await session.play()
    let waiting = ContinuousClock.now + .seconds(2)
    while worker.waitingReaders == 0 && ContinuousClock.now < waiting { await Task.yield() }
    XCTAssertGreaterThan(worker.waitingReaders, 0)
    let before = backend.videoPTS.count
    XCTAssertGreaterThan(before, 0)
    let starved = ContinuousClock.now + .seconds(2)
    while await session.state != .buffering && ContinuousClock.now < starved {
      let last =
        [backend.videoPTS.last, backend.audioPTS.last].compactMap { $0 }.max {
          CMTimeCompare($0, $1) < 0
        }
        ?? .zero
      backend.currentTime = CMTimeAdd(last, CMTime(value: 1, timescale: 24))
      _ = await session.pump()
      await Task.yield()
    }
    inputAssertEqual(await session.state, .buffering)
    inputAssertEqual(backend.rate, 0)
    let frozen = backend.currentTime
    server.releaseDelayedBodies()
    let completed = expectation(
      description: "live input resumes and drains before disconnect failure")
    let joining = Task {
      await worker.join()
      completed.fulfill()
    }
    await fulfillment(of: [completed], timeout: 2)
    XCTAssertGreaterThan(backend.videoPTS.count, before)
    if backend.videoPTS.indices.contains(before) {
      XCTAssertGreaterThan(
        CMTimeCompare(backend.videoPTS[before], backend.videoPTS[before - 1]), 0)
    }
    inputAssertEqual(backend.currentTime, frozen)
    inputAssertEqual(await session.state, .playing)
    inputAssertEqual(await session.automaticReconnectCount, 0)
    inputAssertTrue(await session.peakPendingBytes <= 64 * 1024 * 1024)
    inputAssertTrue(await session.peakRetainedOutputBytes <= 64 * 1024 * 1024)
    backend.currentTime = CMTime(value: 5, timescale: 1)
    _ = await session.pump()
    inputAssertEqual(await session.state, .failed)
    await session.stop()
    await joining.value
  }

  func testAudioLayoutChangeKeepsVideoAndSurround() async throws {
    let result = try await collect("audio_layout")
    XCTAssertGreaterThan(result.frames.filter { $0.channels == 1 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.channels == 6 && $0.pts > 2.25 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts > 2.25 }.count, 0)
  }

  func testWrapBackwardDiscontinuityAndForwardGapRemainDistinct() async throws {
    let wrap = try await collect("pts_wrap")
    for kind in ["video", "audio"] {
      let frames = wrap.frames.filter { $0.kind == kind }
      let times = frames.map(\.pts)
      XCTAssertGreaterThan((times.max() ?? 0) - (times.min() ?? 0), 3)
      XCTAssertLessThan((times.max() ?? 0) - (times.min() ?? 0), 5)
      inputAssertEqual(Set(frames.map(\.epoch)).count, 1)
    }
    let backward = try await collect("pts_backward")
    XCTAssertGreaterThan(
      Set(backward.frames.map(\.epoch)).count, 1,
      "backward timestamp reset needs a new native epoch")
    for kind in ["video", "audio"] {
      XCTAssertGreaterThan(
        backward.frames.filter { $0.kind == kind && $0.epoch > 0 }.count, 0)
    }
    let gap = try await collect("pts_gap")
    for kind in ["video", "audio"] {
      let frames = gap.frames.filter { $0.kind == kind }
      let differences = zip(frames, frames.dropFirst()).map { $1.pts - $0.pts }
      XCTAssertGreaterThan(differences.max() ?? 0, 1.9, "source PTS gap was compacted")
      inputAssertEqual(Set(frames.map(\.epoch)).count, 1)
    }
  }
}
