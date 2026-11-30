// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import ImageIO
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// Ordinary playback of a local BS4K MMT recording through the shared worker.
/// The recording is a local fixture that is not distributed.
final class MMTPlaybackTests: XCTestCase, @unchecked Sendable {
  static var fixtureURL: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/bs4k-hlg.mmts")
  }
  private var fixture: URL { Self.fixtureURL }

  static func adoptOrigin(
    _ source: PreparedSource, wallLimit: TimeInterval, byteOffset: UInt64? = nil
  ) async throws -> NativeRecordingOrigin {
    let first = try await source.open(
      purpose: byteOffset == nil ? .prepare : .recordingSeek,
      seek: byteOffset.map { .byteOffset($0) })
    var config = KirinoAppleWorkerConfig()
    config.demux.max_prepare_milliseconds = 240_000
    config.demux.max_prepare_bytes = 32 << 20
    if let byteOffset {
      config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      config.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
      config.seek_target.physical_byte = byteOffset
    }
    let firstMedia = try OpenedMediaInput(raw: first, prepared: source, config: &config)
    if wallLimit > 0 {
      var raw: OpaquePointer?
      var report = KirinoDemuxOpenInfo()
      var failure = KirinoAppleFailureDetail()
      XCTAssertEqual(
        firstMedia.consume(worker: &raw, report: &report, failure: &failure), KIRINO_OK)
      let worker = try XCTUnwrap(raw)
      defer { kirino_apple_worker_destroy(worker) }
      var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
      let deadline = Date().addingTimeInterval(wallLimit)
      var steps = 0
      while steps < 10000 && Date() < deadline
        && (steps == 0
          || NativeRecordingOrigin(analysis: firstMedia.analysis.handle)?.information.mediaOrigin
            == nil)
      {
        steps += 1
        var step = KirinoAppleStepView()
        let status = kirino_apple_worker_step(worker, &demand, &step)
        for offer in [step.audio, step.video] where offer.available {
          var media: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK
          )
          kirino_apple_media_release(media)
        }
        if status != KIRINO_OK && status != KIRINO_AGAIN {
          XCTFail("worker status \(status)")
          break
        }
      }
    }
    let found = try XCTUnwrap(
      NativeRecordingOrigin(analysis: firstMedia.analysis.handle), "no origin publication")
    XCTAssertTrue(source.adoptRecordingOrigin(found, connection: first.connection))
    first.driver.cancel()
    await first.driver.join()
    return found
  }

  /// Only formats and times are kept: holding decoded 4K samples would
  /// exhaust the worker's caller-held budget.
  private struct Collected: @unchecked Sendable {
    var audioFormat: CMFormatDescription?
    var videoFormat: CMFormatDescription?
    var audio: [CMTime] = []
    var video: [CMTime] = []
  }

  private func play(
    audio wantedAudio: Int, video wantedVideo: Int, source: PlaybackSourceContext? = nil,
    firstVideo: (@Sendable (CMSampleBuffer) -> Void)? = nil
  ) async throws -> Collected {
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults { result in
      if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
        print("MMT selection \(result)")
      }
    }
    let enough = expectation(description: "worker delivers MMT audio and video")
    let consumer = Task {
      var collected = Collected()
      var fulfilled = false
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let time = CMSampleBufferGetPresentationTimeStamp(media.sample)
          if media.kind == .audio {
            collected.audioFormat =
              collected.audioFormat ?? CMSampleBufferGetFormatDescription(media.sample)
            collected.audio.append(time)
          }
          if media.kind == .video {
            if collected.videoFormat == nil { firstVideo?(media.sample) }
            collected.videoFormat =
              collected.videoFormat ?? CMSampleBufferGetFormatDescription(media.sample)
            collected.video.append(time)
          }
          if !fulfilled, collected.audio.count >= wantedAudio, collected.video.count >= wantedVideo
          {
            fulfilled = true
            enough.fulfill()
          }
        case .failed(let failure, _, _, _):
          XCTFail("MMT worker failed \(failure)")
        case .ended:
          if !fulfilled { XCTFail("MMT worker ended early") }
        default:
          if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
            print("MMT event \(event)")
          }
        }
        worker.events.acknowledgeUnstaged(event)
      }
      return collected
    }
    worker.start(
      source: try PreparedSource(source ?? PlaybackSourceContext(.file(fixture))),
      purpose: .prepare,
      service: .automatic, generation: 1)
    await fulfillment(of: [enough], timeout: 60)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    return await consumer.value
  }

  func testLocalRecordingDeliversHLGVideoAndStereoAudioTogether() async throws {
    let collected = try await play(audio: 100, video: 20)
    let video = try XCTUnwrap(collected.videoFormat)
    let dimensions = CMVideoFormatDescriptionGetDimensions(video)
    XCTAssertEqual(dimensions.width, 3840)
    XCTAssertEqual(dimensions.height, 2160)
    let audio = try XCTUnwrap(collected.audioFormat)
    let stream = try XCTUnwrap(CMAudioFormatDescriptionGetStreamBasicDescription(audio)?.pointee)
    XCTAssertEqual(stream.mSampleRate, 48000)
    XCTAssertEqual(stream.mChannelsPerFrame, 2)
    for times in [collected.audio, collected.video] {
      XCTAssertTrue(times.allSatisfy { $0.isValid })
      XCTAssertEqual(times, times.sorted(), "presentation order")
    }
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }

  private struct CaptureOutcome: Equatable {
    let color: ImageOutputColor
    let width, height: Int
  }
  /// Captures the first decoded video frame as `.source` and as `.sdr` HEIF.
  private func captureFirstVideo(
    _ source: PlaybackSourceContext? = nil
  ) async throws -> [Result<CaptureOutcome, ImageCaptureFailure>] {
    let outputs = Locked<[Result<CaptureOutcome, ImageCaptureFailure>]>([])
    _ = try await play(audio: 1, video: 1, source: source) { sample in
      guard let pixel = CMSampleBufferGetImageBuffer(sample) else { return }
      let id = PlaybackSourceID(value: 1)
      let identity = PresentationIdentity(
        scope: PresentationScope(sourceID: id, generation: 1, epoch: 0),
        nativeEpoch: 0,
        sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
        trackID: PlaybackTrackID(sourceID: id, value: 1), pts: .invalid,
        duration: .invalid)
      for hdrVideo in [HDRVideoImage.preserve(.heif(quality: 0.8)), .sdr(.heif(quality: 0.8))] {
        let result = Result {
          let captured = try ImageCapture.render(
            ImageCapture.copy(
              ObservedVideo(
                pixelBuffer: pixel, sample: sample, identity: identity,
                output: .normal,
                stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 1)),
              captions: nil, budget: PresentationBudget()),
            request: .init(hdrVideo: hdrVideo))
          return CaptureOutcome(
            color: captured.metadata.outputColor, width: captured.image.width,
            height: captured.image.height)
        }.mapError { $0 as? ImageCaptureFailure ?? .encodingFailed }
        outputs.withLock { $0.append(result) }
      }
    }
    return outputs.withLock { $0 }
  }

  func testRealHLGVideoCapturesAsHLGAndAsMappedSDR() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let outcomes = try await captureFirstVideo()
    XCTAssertEqual(
      outcomes,
      [
        .success(.init(color: .hlg, width: 3840, height: 2160)),
        .success(.init(color: .sRGBMappedFromHLG, width: 3840, height: 2160)),
      ])
  }

  @OutputActor func testSyntheticColorRecordingsCaptureThroughPlaybackSession() async throws {
    let fixtures = fixture.deletingLastPathComponent()
    for (name, color, transfer, depth) in [
      ("hevc-pq-hdr10.ts", ImageOutputColor.pq, 16, 10),
      ("hevc-pq-hdr10.mmts", .pq, 16, 10),
      ("avc-xvycc.ts", .sRGB, 11, 8),
    ] {
      let url = fixtures.appendingPathComponent(name)
      try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "Missing \(name)")
      let backend = FakeOutput()
      backend.autoComplete = true
      backend.onVideoSample = { [weak backend] in backend?.displayedSample = $0 }
      let session = PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
      addTeardownBlock { await session.stop() }
      _ = try await session.prepare(PlaybackSourceContext(.file(url)))
      try await session.play()
      let captured = try await session.captureImage(
        .init(
          includeCaptions: false, sdrVideo: .png,
          hdrVideo: .preserve(.heif(quality: 1))))
      XCTAssertEqual(
        captured.metadata.sourceVideoMetadata.transferCharacteristics, UInt16(transfer), name)
      XCTAssertEqual(captured.metadata.outputColor, color, name)
      XCTAssertEqual([captured.image.width, captured.image.height], [320, 180], name)
      let data = try XCTUnwrap(captured.encodedData, name)
      let reader = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil), name)
      let properties = try XCTUnwrap(
        CGImageSourceCopyPropertiesAtIndex(reader, 0, nil) as? [String: Any], name)
      XCTAssertEqual(properties[kCGImagePropertyDepth as String] as? Int, depth, name)
      await session.stop()
    }
  }

  func testRealBS4KSDRVideoCapturesAsSRGB() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs4k-sdr.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "BS4K SDR fixture missing")
    let outcomes = try await captureFirstVideo(PlaybackSourceContext(.file(url)))
    XCTAssertEqual(
      outcomes,
      [
        .success(.init(color: .sRGB, width: 3840, height: 2160)),
        .success(.init(color: .sRGB, width: 3840, height: 2160)),
      ])
  }

  /// The recording's first B62 caption appears about 19 s in.
  func testRealBS8KCaptionsRenderAtVideoResolution() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "8K fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    var applied = await session.captionInformation()
    let deadline = ContinuousClock.now + .seconds(45)
    while applied.caption.state != .available, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(250))
      applied = await session.captionInformation()
    }
    XCTAssertEqual(
      applied.caption.state, .available, "failure \(String(describing: applied.caption.failure))")
    XCTAssertEqual(applied.geometry?.target.pixelWidth, 7680)
    XCTAssertEqual(applied.caption.image?.size, CGSize(width: 7680, height: 4320))
    await session.stop()
  }

  /// Burns a white caption into the first decoded frame of each 4K broadcast format, as
  /// Picture in Picture does, with their own color metadata.
  func testRealMMTVideoComposesPiPCaptions() async throws {
    let directory = fixture.deletingLastPathComponent()
    let cases = ["bs4k-sdr.mmts", "bs4k-hlg.mmts"]
    let available = cases.filter {
      FileManager.default.fileExists(atPath: directory.appendingPathComponent($0).path)
    }
    try XCTSkipIf(available.isEmpty, "MMT fixtures missing")
    let compositor = try await YUVCaptionCompositor.make()
    for name in available {
      let copied = Locked<DisplayImageSource?>(nil)
      _ = try await play(
        audio: 1, video: 1,
        source: PlaybackSourceContext(.file(directory.appendingPathComponent(name)))
      ) { sample in
        guard let pixel = CMSampleBufferGetImageBuffer(sample) else { return }
        copied.withLock {
          $0 = try? ImageCapture.copy(
            ObservedVideo(
              pixelBuffer: pixel, sample: sample, identity: Self.identity,
              output: .pictureInPicture,
              stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 1)),
            captions: nil, budget: PresentationBudget())
        }
      }
      let source = try XCTUnwrap(copied.withLock { $0 }, name)
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(source.sample))
      let canvas = CGSize(
        width: CVPixelBufferGetWidth(pixel), height: CVPixelBufferGetHeight(pixel))
      let white = Data(repeating: 255, count: 64 * 64 * 4)
      let image = try XCTUnwrap(
        CGImage(
          width: 64, height: 64, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: 256,
          space: CGColorSpace(name: CGColorSpace.sRGB)!,
          bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
          provider: XCTUnwrap(CGDataProvider(data: white as CFData)), decode: nil,
          shouldInterpolate: false, intent: .defaultIntent))
      let captions = AppliedCaptionSnapshot(
        scope: CaptionScope(generation: 1, revision: 1), sequence: 1,
        image: CaptionImage(
          start: .invalid, end: .invalid, size: canvas,
          regions: [.init(rect: CGRect(x: 0, y: 0, width: 64, height: 64), image: image)]),
        position: .invalid)
      do {
        let result = try await compositor.compose(
          sample: source.sample, identity: Self.identity, captions: captions)
        XCTAssertNotEqual(
          try YUVReference.codes(result.sample, plane: 0, depth: 10).prefix(8),
          try YUVReference.codes(source.sample, plane: 0, depth: 10).prefix(8), name)
      } catch {
        XCTFail("\(name): \(error)")
      }
    }
  }

  /// PiP does not show video above 3840×2160: the 8K recording is refused before any
  /// PiP copy is made, and playback itself continues.
  func testRealBS8KPiPIsNotSupported() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "8K fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    await session.setPictureInPictureEnabled(true)
    try await session.play()
    await session.setPictureInPictureActive(true)
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    var failure: PictureInPictureFailure?
    let deadline = ContinuousClock.now + .seconds(20)
    while failure == nil, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(100))
      failure = await session.pictureInPictureFailure()
    }
    XCTAssertEqual(failure, .notSupported)
    let snapshot = await session.pictureInPicturePlaybackSnapshot()
    XCTAssertEqual(snapshot.failure, .notSupported)
    let usage = await session.pictureInPictureUsage()
    XCTAssertEqual(usage.peakYUVBytes, 0)
    let state = await session.state
    XCTAssertEqual(state, .playing)
    await session.stop()
  }

  private static var identity: PresentationIdentity {
    let id = PlaybackSourceID(value: 1)
    return PresentationIdentity(
      scope: PresentationScope(sourceID: id, generation: 1, epoch: 0),
      nativeEpoch: 0,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: PlaybackTrackID(sourceID: id, value: 1), pts: .invalid, duration: .invalid)
  }

  /// AVKit shows a spinner for an invalid PiP range. MMT recordings have no seekable
  /// range, so PiP uses their estimated observed span.
  func testRealMMTRecordingGivesPiPAValidRange() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    var range = CMTimeRange.invalid
    let deadline = ContinuousClock.now + .seconds(10)
    while !range.isValid || range.duration.isPositiveInfinity, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(100))
      range = await session.pictureInPicturePlaybackSnapshot().range
    }
    XCTAssertTrue(range.isValid)
    XCTAssertEqual(CMTimeGetSeconds(range.duration), 251.8, accuracy: 1)
    await session.stop()
  }

  func testRealBS8KVideoCapturesAtFullSize() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "8K fixture missing")
    let outcomes = try await captureFirstVideo(PlaybackSourceContext(.file(url)))
    XCTAssertEqual(
      outcomes,
      [
        .success(.init(color: .hlg, width: 7680, height: 4320)),
        .success(.init(color: .sRGBMappedFromHLG, width: 7680, height: 4320)),
      ])
  }

  func testAudioOffKeepsVideoAndStopsAudio() async throws {
    let worker = MediaWorker()
    let source = Locked<PlaybackSourceID?>(nil)
    let disabled = expectation(description: "audio selection reports disabled")
    disabled.assertForOverFulfill = false
    let selections = worker.events.consumeSelectionResults { result in
      source.withLock { $0 = $0 ?? result.sourceID }
      if result.availability == .disabled { disabled.fulfill() }
    }
    let videoAfterOff = expectation(description: "video continues after audio OFF")
    let state = Locked((off: false, requested: false, audioAfterOff: 0, videoAfterOff: 0, video: 0))
    let consumer = Task {
      for await event in worker.events {
        if case .media(let media, _) = event {
          var request: PlaybackSourceID?
          state.withLock { s in
            if media.kind == .video { s.video += 1 }
            if s.off {
              if media.kind == .audio {
                s.audioAfterOff += 1
              } else {
                s.videoAfterOff += 1
              }
            }
            if s.videoAfterOff == 20 { videoAfterOff.fulfill() }
            // The source is known only after the first selection result.
            if s.video >= 5 && !s.off && !s.requested, let id = source.withLock({ $0 }) {
              s.requested = true
              request = id
            }
          }
          if let request {
            worker.selectAudio(
              .init(
                sourceID: request, requestRevision: 1, target: .disabled,
                dualMono: .default, position: .init(value: 0, timescale: 1, valid: false)))
          }
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1)
    await fulfillment(of: [disabled], timeout: 60)
    state.withLock { $0.off = true }
    await fulfillment(of: [videoAfterOff], timeout: 60)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    // Offers already published before the command may still arrive once.
    XCTAssertLessThanOrEqual(state.withLock { $0.audioAfterOff }, 1)
  }
  /// A resumed BS8K recording starts at a byte position. Its full TLV
  /// context repeats about every 4.2 MB, so the worker must reach a context
  /// and a random access point before its recovery bound.
  func testBS8KByteSeekDeliversAudioAndVideo() async throws {
    let fixture = Self.fixtureURL.deletingLastPathComponent().appendingPathComponent(
      "bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "BS8K fixture missing")
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: fixture.resolvingSymlinksInPath().path)[
        .size]
        as? NSNumber)?.uint64Value)
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let enough = expectation(description: "worker delivers media after byte seek")
    let failed = Locked<String?>(nil)
    let state = Locked((audio: 0, video: 0, done: false))
    let consumer = Task {
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let fulfil = state.withLock { s -> Bool in
            if media.kind == .audio { s.audio += 1 } else if media.kind == .video { s.video += 1 }
            guard !s.done, s.audio >= 50, s.video >= 10 else { return false }
            s.done = true
            return true
          }
          if fulfil { enough.fulfill() }
        case .failed(let failure, _, _, _):
          failed.withLock { $0 = "\(failure)" }
          enough.fulfill()
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic, generation: 1, seek: .byteOffset(size / 2))
    await fulfillment(of: [enough], timeout: 120)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    XCTAssertNil(failed.withLock { $0 }, "BS8K byte seek failed")
    XCTAssertTrue(state.withLock { $0.done })
  }
  /// Restoring a position seeks right after prepare. The recording's origin
  /// comes from its head, so prepare establishes it before returning.
  func testBS8KByteSeekRightAfterPrepareReportsElapsed() async throws {
    let fixture = Self.fixtureURL.deletingLastPathComponent().appendingPathComponent(
      "bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "BS8K fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    _ = try await session.seek(toByteFraction: 0.5)
    var elapsed: PlaybackTime?
    for _ in 0..<50 where elapsed == nil {
      try await Task.sleep(for: .milliseconds(100))
      elapsed = await session.position().elapsed
    }
    let value = try XCTUnwrap(elapsed, "elapsed stays unknown after an early byte seek")
    XCTAssertGreaterThan(CMTimeGetSeconds(value.cmTime), 10)
    await session.stop()
  }
  func testByteSeekResumesLaterAudioAndVideo() async throws {
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: fixture.resolvingSymlinksInPath().path)[
        .size]
        as? NSNumber)?.uint64Value)
    let first = try await play(audio: 1, video: 0)
    let start = try XCTUnwrap(first.audio.first)
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let enough = expectation(description: "worker delivers media after byte seek")
    let state = Locked((audio: [CMTime](), video: [CMTime](), done: false))
    let consumer = Task {
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let time = CMSampleBufferGetPresentationTimeStamp(media.sample)
          let fulfil = state.withLock { s -> Bool in
            if media.kind == .audio {
              s.audio.append(time)
            } else if media.kind == .video {
              s.video.append(time)
            }
            guard !s.done, s.audio.count >= 50, s.video.count >= 10 else { return false }
            s.done = true
            return true
          }
          if fulfil { enough.fulfill() }
        case .failed(let failure, _, _, _): XCTFail("MMT byte seek failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1, seek: .byteOffset(size / 2))
    await fulfillment(of: [enough], timeout: 120)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    let (audio, video) = state.withLock { ($0.audio, $0.video) }
    // The recording is about ten minutes long, so its middle is well past the start.
    XCTAssertGreaterThan(CMTimeGetSeconds(CMTimeSubtract(try XCTUnwrap(audio.first), start)), 60)
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(audio[0], try XCTUnwrap(video.first)))), 1)
  }

  func testByteSeekKeepsRecordingStart() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: fixture.resolvingSymlinksInPath().path)[
        .size]
        as? NSNumber)?.uint64Value)
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture)))
    let head = try await Self.adoptOrigin(source, wallLimit: 20)
    XCTAssertNotNil(
      head.information.mediaOrigin, "real MMT head must establish its shared media origin")
    let headStart = head.information
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let gotMedia = expectation(description: "worker delivers media after byte seek")
    let state = Locked(false)
    let consumer = Task {
      for await event in worker.events {
        switch event {
        case .media:
          if state.withLock({
            let was = $0
            $0 = true
            return !was
          }) {
            gotMedia.fulfill()
          }
        case .failed(let failure, _, _, _): XCTFail("MMT byte seek failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: source, purpose: .recordingSeek, service: .automatic, generation: 1,
      seek: .byteOffset(size / 2))
    await fulfillment(of: [gotMedia], timeout: 120)
    var latest: RecordingStartInformation?
    for _ in 0..<200 {
      if let value = worker.information?.latest()?.recordingStart {
        latest = value
        if value.estimatedDate != nil { break }
      }
      try await Task.sleep(nanoseconds: 50_000_000)
    }
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    let start = try XCTUnwrap(latest, "seek worker never published recordingStart")
    XCTAssertEqual(start.originIdentity, headStart.originIdentity)
    XCTAssertEqual(start.mediaOrigin, headStart.mediaOrigin)
    if start.estimatedDate == nil {
      XCTAssertNil(headStart.estimatedDate, "a qualified head date must survive seek")
      return
    }
    XCTAssertTrue(
      start.reliability == .headVerified || start.reliability == .continuityAssumed, "\(start)")
    if headStart.reliability == .headVerified, let a = headStart.estimatedDate,
      let b = start.estimatedDate
    {
      if let l1 = headStart.lowerBound, let u1 = headStart.upperBound, let l2 = start.lowerBound,
        let u2 = start.upperBound
      {
        XCTAssertLessThan(max(l1, l2), min(u1, u2), "ranges do not intersect")
      }
      XCTAssertLessThan(abs(a.timeIntervalSince(b)), 1)
    }
    if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
      print("MMT seek start \(start) head \(headStart)")
    }
  }

  // Model an audio renderer accepting about one second ahead of the clock,
  // plus about 2.7 s of staged audio. At this recording's ~73 Mbit/s, the
  // resulting compressed video backlog must not reset the video decoder.
  func testBS8KCompressedVideoBacklogKeepsTheDecoder() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "8K fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run {
      backend.autoComplete = true
      backend.maximumAudioLead = CMTime(seconds: 1, preferredTimescale: 90000)
    }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    try await session.play()
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    // The first packet loss in the recording is near 6.8 s.
    var observation = await session.observation()
    let deadline = Date().addingTimeInterval(60)
    while Date() < deadline, observation.state != .failed,
      !observation.position.valid
        || observation.position.value < 5 * Int64(observation.position.timescale)
    {
      try await Task.sleep(for: .milliseconds(100))
      observation = await session.observation()
    }
    XCTAssertNotEqual(observation.state, .failed)
    XCTAssertGreaterThanOrEqual(
      observation.position.value, 5 * Int64(observation.position.timescale))
    XCTAssertEqual(observation.limitsReached, 0)
    await session.stop()
  }

  func testBS8KQualifiedRecordingOrigin() async throws {
    let url = fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "8K fixture missing")
    let source = try PreparedSource(PlaybackSourceContext(.file(url)))
    let origin = try await Self.adoptOrigin(source, wallLimit: 240)
    XCTAssertNotNil(origin.information.mediaOrigin)
    XCTAssertNotNil(origin.information.estimatedDate, "qualified NTP input must establish UTC")
    XCTAssertEqual(origin.information.reliability, .headVerified)
    XCTAssertNotNil(origin.information.lowerBound)
    XCTAssertNotNil(origin.information.upperBound)
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: url.resolvingSymlinksInPath().path)[.size]
        as? NSNumber)?.uint64Value)
    for offset in [size / 2, size / 3] {
      let sought = try await Self.adoptOrigin(source, wallLimit: 240, byteOffset: offset)
      XCTAssertEqual(sought.information.originIdentity, origin.information.originIdentity)
      XCTAssertEqual(sought.information.mediaOrigin, origin.information.mediaOrigin)
      XCTAssertEqual(sought.information.estimatedDate, origin.information.estimatedDate)
      XCTAssertEqual(sought.information.reliability, .headVerified)
    }
  }

  @MainActor
  func testRealMMTPositionAcrossTwoByteSeeks() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let session = await PlaybackSession()
    await session.setMuted(true)
    do {
      _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
      var head = await session.position()
      let deadline = Date().addingTimeInterval(20)
      while head.recordingStart.mediaOrigin == nil && Date() < deadline {
        try await Task.sleep(nanoseconds: 50_000_000)
        head = await session.position()
      }
      XCTAssertNotNil(head.recordingStart.mediaOrigin)
      let identity = head.recordingStart.originIdentity
      for fraction in [0.5, 0.3] {
        let result = try await session.seek(toByteFraction: fraction)
        XCTAssertEqual(result.actual.recordingStart.originIdentity, identity)
        XCTAssertEqual(result.actual.recordingStart.mediaOrigin, head.recordingStart.mediaOrigin)
        XCTAssertNotNil(result.actual.elapsed)
        XCTAssertNotNil(result.actual.bytePosition)
      }
      await session.stop()
    } catch {
      await session.stop()
      throw error
    }
  }

  /// Media enqueued after the latest output flush, which is the seek's.
  @OutputActor private final class FlushMarks {
    var video = 0, audio = 0
    func install(on backend: FakeOutput) {
      backend.onGlobalFlush = { [unowned self, unowned backend] in
        video = backend.videoPTS.count
        audio = backend.audioPTS.count
      }
    }
  }
  private struct TimeSeekLanding {
    /// Seconds from the recording start.
    let requested, elapsed, firstVideo, firstAudio: Double
    /// The earliest video enqueued after the seek, which must not
    /// precede the first.
    let earliestVideo: Double
  }
  /// A playing session over an MMT recording whose elapsed-time seek is available.
  private struct SeekingSession {
    let session: PlaybackSession
    let backend: FakeOutput
    let marks: FlushMarks
    let origin: PlaybackTime
    let duration: PlaybackTime?
    let tasks: [Task<Void, Never>]
    func stop() async {
      for task in tasks { task.cancel() }
      await session.stop()
    }
  }
  private func seekingSession(
    _ context: PlaybackSourceContext, limits: PlaybackLimits = PlaybackLimits()
  ) async throws -> SeekingSession {
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let marks = await FlushMarks()
    await marks.install(on: backend)
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { MediaWorker() })
    _ = try await session.prepare(context)
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    var position = await session.position()
    let deadline = Date().addingTimeInterval(20)
    while position.seekCapabilities.exactElapsed != .available, Date() < deadline {
      try await Task.sleep(for: .milliseconds(100))
      position = await session.position()
    }
    let value = SeekingSession(
      session: session, backend: backend, marks: marks,
      origin: position.recordingStart.mediaOrigin ?? .invalid,
      duration: position.recordingTime?.duration,
      tasks: [clock, display])
    guard position.seekCapabilities.exactElapsed == .available,
      position.recordingStart.mediaOrigin != nil
    else {
      await value.stop()
      XCTFail("MMT time seek stays unavailable: \(position.seekCapabilities)")
      throw PlaybackFailure.unsupported
    }
    return value
  }
  private func seek(_ s: SeekingSession, to target: Double, mode: RecordingSeekMode = .exact)
    async throws -> TimeSeekLanding
  {
    let started = Date()
    let result = try await s.session.seek(
      toElapsed: PlaybackTime(value: Int64(target * 1000), timescale: 1000, epoch: 0), mode: mode)
    var media: (video: [CMTime], audio: [CMTime]) = ([], [])
    for _ in 0..<100 {
      media = await OutputActor.run {
        (
          Array(s.backend.videoPTS.dropFirst(s.marks.video)),
          Array(s.backend.audioPTS.dropFirst(s.marks.audio))
        )
      }
      if !media.video.isEmpty && !media.audio.isEmpty { break }
      try await Task.sleep(for: .milliseconds(50))
    }
    func elapsed(_ time: CMTime?) throws -> Double {
      CMTimeGetSeconds(
        CMTimeSubtract(try XCTUnwrap(time, "no media after seek to \(target)"), s.origin.cmTime))
    }
    let landing = TimeSeekLanding(
      requested: target,
      elapsed: CMTimeGetSeconds(
        try XCTUnwrap(result.actual.elapsed, "seek reports no elapsed time").cmTime),
      firstVideo: try elapsed(media.video.first), firstAudio: try elapsed(media.audio.first),
      earliestVideo: try elapsed(media.video.min()))
    if ProcessInfo.processInfo.environment["KIRINO_MMT_TRACE"] != nil {
      print("MMT \(mode) time seek \(landing) in \(Date().timeIntervalSince(started)) s")
    }
    return landing
  }
  private func assertLandsExactly(_ landing: TimeSeekLanding, _ label: String) {
    // One 59.94 Hz frame and one 1024-sample AAC frame at 48 kHz.
    XCTAssertEqual(landing.elapsed, landing.requested, accuracy: 0.017, "\(label) \(landing)")
    XCTAssertEqual(landing.firstVideo, landing.requested, accuracy: 0.017, "\(label) \(landing)")
    XCTAssertEqual(landing.firstAudio, landing.requested, accuracy: 0.022, "\(label) \(landing)")
    XCTAssertEqual(
      landing.earliestVideo, landing.firstVideo, "\(label): video from before the seek \(landing)")
  }
  private var eightK: URL {
    fixture.deletingLastPathComponent().appendingPathComponent("bs8k-multichannel.mmts")
  }

  /// A media-time seek in MMT starts at a byte position estimated before the
  /// time and trims to it, so video and audio start at the requested time,
  /// forward and backward, and no media from before the seek follows it.
  func testExactTimeSeekStartsAudioAndVideoAtTheTime() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    for (url, targets) in [(fixture, [200.0, 30.5, 125.25]), (eightK, [20.0, 7.5])] {
      let s = try await seekingSession(PlaybackSourceContext(.file(url)))
      do {
        for target in targets {
          assertLandsExactly(try await seek(s, to: target), url.lastPathComponent)
        }
      } catch {
        await s.stop()
        throw error
      }
      await s.stop()
    }
  }
  /// Over HTTP the seek opens a range at the estimated position and keeps
  /// the timeline of the recording's head.
  func testHTTPExactTimeSeekStartsAtTheTime() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let server = try HTTPFixtureServer(.range, body: try Data(contentsOf: eightK))
    defer { server.stop() }
    let s = try await seekingSession(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    do {
      for target in [15.0, 4.0] { assertLandsExactly(try await seek(s, to: target), "HTTP") }
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }
  /// A landing well after the time is estimated again from where it landed.
  func testLateTimeSeekRetriesFromItsLanding() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    var limits = PlaybackLimits()
    limits.mmtSeekBackoffMilliseconds = -8000
    let s = try await seekingSession(PlaybackSourceContext(.file(fixture)), limits: limits)
    do {
      let landing = try await seek(s, to: 60)
      XCTAssertEqual(landing.elapsed, 60, accuracy: 0.017, "\(landing)")
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }
  func testHTTPTimeSeekUsesOneRangeInEachDirection() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let server = try HTTPFixtureServer(.range, body: try Data(contentsOf: eightK))
    defer { server.stop() }
    let s = try await seekingSession(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    do {
      for target in [15.0, 4.0] {
        let before = server.requests.count
        let actual = try await seek(s, to: target, mode: .approximate)
        XCTAssertEqual(actual.elapsed, actual.firstVideo, accuracy: 0.001)
        XCTAssertLessThan(abs(actual.firstAudio - actual.firstVideo), 0.1)
        XCTAssertEqual(server.requests.count, before + 1)
      }
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }

  /// An estimate past the time cannot reach it: the seek starts at the first
  /// sample after the estimated position and reports that, not the request.
  func testTimeSeekPastItsEstimateStartsAtTheFirstLaterSample() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: fixture.resolvingSymlinksInPath().path)[
        .size]
        as? NSNumber)?.uint64Value)
    let source = try PreparedSource(PlaybackSourceContext(.file(fixture)))
    let head = try await Self.adoptOrigin(source, wallLimit: 20)
    let origin = try XCTUnwrap(head.information.mediaOrigin)
    func start(_ target: RecordingSeekTarget) async throws -> MediaSourceStamp {
      let worker = MediaWorker()
      let selections = worker.events.consumeSelectionResults()
      let prepared = expectation(description: "seek start")
      let start = Locked<MediaSourceStamp?>(nil)
      let consumer = Task {
        for await event in worker.events {
          switch event {
          case .seekPrepared(.sample(let stamp), _):
            if start.withLock({
              let first = $0 == nil
              $0 = $0 ?? stamp
              return first
            }) {
              prepared.fulfill()
            }
          case .failed(let failure, _, _, _):
            XCTFail("MMT time seek failed \(failure)")
            prepared.fulfill()
          default: break
          }
          worker.events.acknowledgeUnstaged(event)
        }
      }
      worker.start(
        source: source, purpose: .recordingSeek, service: .automatic, generation: 1, seek: target)
      await fulfillment(of: [prepared], timeout: 120)
      worker.cancel()
      selections.cancel()
      await worker.join()
      consumer.cancel()
      return try XCTUnwrap(start.withLock { $0 })
    }
    func elapsed(_ stamp: MediaSourceStamp) -> Double {
      CMTimeGetSeconds(CMTimeSubtract(stamp.pts.cmTime, origin.cmTime))
    }
    // The middle of the recording is about two minutes in.
    let middle = try await start(.byteOffset(size / 2))
    let before = PlaybackTime(CMTimeAdd(origin.cmTime, CMTime(value: 60, timescale: 1)), epoch: 0)
    let late = try await start(.estimatedMediaTime(before, byteOffset: size / 2, readAllowance: 0))
    XCTAssertEqual(
      elapsed(late), elapsed(middle), accuracy: 0.001, "starts where the byte position does")
    XCTAssertGreaterThan(elapsed(late), 100)
    let after = PlaybackTime(CMTimeAdd(middle.pts.cmTime, CMTime(value: 2, timescale: 1)), epoch: 0)
    let trimmed = try await start(
      .estimatedMediaTime(after, byteOffset: size / 2, readAllowance: 16 << 20))
    XCTAssertEqual(
      elapsed(trimmed), elapsed(middle) + 2, accuracy: 0.017, "trims forward to the time")
  }
  /// An approximate seek starts at the estimated byte position without
  /// trimming and reports where it lands.
  func testApproximateTimeSeekReportsWhereItLands() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let s = try await seekingSession(PlaybackSourceContext(.file(fixture)))
    do {
      let position = await s.session.position()
      XCTAssertEqual(position.seekCapabilities.elapsed, .available)
      let landing = try await seek(s, to: 150, mode: .approximate)
      XCTAssertEqual(landing.elapsed, landing.firstVideo, accuracy: 0.001)
      XCTAssertEqual(landing.elapsed, 150, accuracy: 10, "the byte estimate is near the time")
      XCTAssertLessThan(abs(landing.firstAudio - landing.firstVideo), 0.1)
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }
  /// The last second of a recording plays to its end, and stop returns the
  /// session to idle without further output. The recording loses its media
  /// from about 23.8 s to 24.46 s, so a seek into that loss starts at the
  /// first later sample and reports it.
  func testTimeSeekNearTheEndPlaysTheTailAndStops() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let s = try await seekingSession(PlaybackSourceContext(.file(eightK)))
    do {
      let duration = try XCTUnwrap(s.duration).cmTime.seconds
      let lost = try await seek(s, to: 24)
      XCTAssertEqual(lost.elapsed, lost.firstVideo, accuracy: 0.001, "\(lost)")
      XCTAssertEqual(lost.elapsed, 24.46, accuracy: 0.02, "\(lost)")
      assertLandsExactly(try await seek(s, to: duration - 1), "tail")
      var observation = await s.session.observation()
      let deadline = Date().addingTimeInterval(30)
      while observation.state != .ended, observation.state != .failed, Date() < deadline {
        try await Task.sleep(for: .milliseconds(100))
        observation = await s.session.observation()
      }
      XCTAssertEqual(observation.state, .ended)
      let position = await s.session.position()
      XCTAssertEqual(position.bytePosition?.basis, .endOfInput)
      let last = await OutputActor.run { s.backend.videoPTS.last }
      XCTAssertEqual(
        CMTimeGetSeconds(CMTimeSubtract(try XCTUnwrap(last), s.origin.cmTime)), duration,
        accuracy: 1)
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
    let stopped = await s.session.observation()
    XCTAssertEqual(stopped.state, .idle)
    XCTAssertEqual(stopped.activeWorkers, 0)
    let count = await OutputActor.run { s.backend.videoPTS.count + s.backend.audioPTS.count }
    try await Task.sleep(for: .milliseconds(500))
    let later = await OutputActor.run { s.backend.videoPTS.count + s.backend.audioPTS.count }
    XCTAssertEqual(later, count, "no output after stop")
  }
  /// The programme presented after a time seek is the one at the new position.
  func testPresentedProgramIsKnownAfterTimeSeek() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let s = try await seekingSession(PlaybackSourceContext(.file(eightK)))
    do {
      await OutputActor.run {
        s.backend.onVideoSample = { [weak backend = s.backend] in backend?.displayedSample = $0 }
      }
      _ = try await seek(s, to: 18)
      var program = await s.session.presentedProgramInformation()
      let deadline = Date().addingTimeInterval(20)
      while program.state != .known, Date() < deadline {
        try await Task.sleep(for: .milliseconds(200))
        program = await s.session.presentedProgramInformation()
      }
      XCTAssertEqual(program.state, .known)
      guard case .mmt = program.programSubject else {
        throw XCTSkip("subject \(program.programSubject)")
      }
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }
  /// While the renderer refuses 8K video, 22.2-channel audio still reaches
  /// it, and decoded output held for the session stays within its bounds.
  @OutputActor func testBS8KVideoBackpressureKeepsAudioSupplied() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let limits = PlaybackLimits()
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.videoResult = .backpressure
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), limits: limits, workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(eightK)))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(30)
    while backend.audioPTS.count < 50, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(20))
    }
    XCTAssertGreaterThanOrEqual(
      backend.audioPTS.count, 50, "audio reaches the renderer while video waits")
    XCTAssertTrue(backend.videoPTS.isEmpty)
    let blocked = await session.observation()
    XCTAssertLessThanOrEqual(blocked.peakPendingBytes, limits.maxPendingBytes)
    XCTAssertLessThanOrEqual(blocked.peakRetainedOutputBytes, limits.maxRetainedOutputBytes)
    XCTAssertEqual(blocked.limitsReached, 0)
    XCTAssertNotEqual(blocked.state, .failed)
    backend.videoResult = .accepted
    _ = await session.pump()
    let resumed = ContinuousClock.now + .seconds(10)
    while backend.videoPTS.isEmpty, ContinuousClock.now < resumed {
      try await Task.sleep(for: .milliseconds(20))
    }
    XCTAssertFalse(backend.videoPTS.isEmpty, "video resumes once accepted")
    let audio = backend.audioPTS.map { CMTimeGetSeconds($0) }
    XCTAssertEqual(Set(audio).count, audio.count, "no audio repeated")
    await session.stop()
  }
  /// The recording's first B62 caption appears about 19 s in. A time seek
  /// back before it clears the caption shown at the later position.
  func testTimeSeekBeforeTheFirstCaptionClearsIt() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: eightK.path), "BS8K fixture missing")
    let s = try await seekingSession(PlaybackSourceContext(.file(eightK)))
    do {
      _ = try await seek(s, to: 19)
      var applied = await s.session.captionInformation()
      let deadline = ContinuousClock.now + .seconds(20)
      while applied.caption.state != .available, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(100))
        applied = await s.session.captionInformation()
      }
      XCTAssertEqual(applied.caption.state, .available, "caption at 19 s")
      XCTAssertNotNil(applied.caption.image)
      let landing = try await seek(s, to: 5)
      XCTAssertEqual(landing.elapsed, 5, accuracy: 0.017)
      // As for TS, the applied caption follows the new position shortly after the seek returns.
      let cleared = ContinuousClock.now + .seconds(1)
      while applied.caption.state == .available, ContinuousClock.now < cleared {
        try await Task.sleep(for: .milliseconds(20))
        applied = await s.session.captionInformation()
      }
      for _ in 0..<10 {
        applied = await s.session.captionInformation()
        XCTAssertNotEqual(
          applied.caption.state, .available, "caption from 19 s after seeking to 5 s")
        XCTAssertNil(applied.caption.image)
        try await Task.sleep(for: .milliseconds(100))
      }
    } catch {
      await s.stop()
      throw error
    }
    await s.stop()
  }
  /// Turning video off keeps audio playing from the same recording.
  func testVideoOffKeepsAudio() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    try await session.play()
    let clock = await backend.advancingClock()
    defer { clock.cancel() }
    try await Task.sleep(for: .seconds(1))
    try await session.selectVideo(.disabled)
    let before = await OutputActor.run { (backend.videoPTS.count, backend.audioPTS.count) }
    try await Task.sleep(for: .seconds(3))
    let after = await OutputActor.run { (backend.videoPTS.count, backend.audioPTS.count) }
    XCTAssertGreaterThan(after.1 - before.1, 100, "about 47 AAC frames per second")
    XCTAssertLessThanOrEqual(after.0 - before.0, 1, "video stays off")
    let observation = await session.observation()
    XCTAssertEqual(observation.state, .playing)
    await session.stop()
  }
  /// Pausing live MMT closes the connection; playing again reconnects and
  /// delivers audio and video from the new connection.
  func testLivePauseReconnectsAndResumes() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let server = try HTTPFixtureServer(.persistent, body: try prefix())
    defer { server.stop() }
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.http(.init(url: server.url, kind: .live))))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    try await Task.sleep(for: .seconds(2))
    await session.pause()
    let deadline = Date().addingTimeInterval(10)
    while server.peerCloseCount == 0, Date() < deadline {
      try await Task.sleep(for: .milliseconds(50))
    }
    XCTAssertEqual(server.peerCloseCount, 1)
    XCTAssertEqual(server.activeConnections, 0)
    let paused = await OutputActor.run { (backend.videoPTS.count, backend.audioPTS.count) }
    try await session.play()
    try await Task.sleep(for: .seconds(3))
    let resumed = await OutputActor.run { (backend.videoPTS.count, backend.audioPTS.count) }
    XCTAssertEqual(server.requests.count, 2, "play reconnects")
    XCTAssertGreaterThan(resumed.0 - paused.0, 60)
    XCTAssertGreaterThan(resumed.1 - paused.1, 60)
    let observation = await session.observation()
    XCTAssertEqual(observation.state, .playing)
    await session.stop()
  }

  /// The first 48 MB of the recording, served over local HTTP.
  private func prefix() throws -> Data {
    let handle = try FileHandle(forReadingFrom: fixture.resolvingSymlinksInPath())
    defer { try? handle.close() }
    return try XCTUnwrap(try handle.read(upToCount: 48 << 20))
  }

  /// An HTTP byte seek opens a new demux at the target. It continues the
  /// head's timeline, so the position restored right after prepare reports
  /// elapsed time as a local seek does.
  func testHTTPByteSeekRightAfterPrepareReportsElapsed() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let server = try HTTPFixtureServer(.range, body: try prefix())
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(
      PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    _ = try await session.seek(toByteFraction: 0.5)
    var elapsed: PlaybackTime?
    for _ in 0..<50 where elapsed == nil {
      try await Task.sleep(for: .milliseconds(100))
      elapsed = await session.position().elapsed
    }
    let value = try XCTUnwrap(elapsed, "elapsed stays unknown after an early HTTP byte seek")
    XCTAssertGreaterThan(CMTimeGetSeconds(value.cmTime), 2)
    await session.stop()
  }
  /// A finite MMT recording reports its duration from its head and tail,
  /// over a file and over HTTP ranges, and the position reports a fraction.
  func testBS8KRecordingReportsDuration() async throws {
    let fixture = Self.fixtureURL.deletingLastPathComponent().appendingPathComponent(
      "bs8k-multichannel.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "BS8K fixture missing")
    let server = try HTTPFixtureServer(.range, body: try Data(contentsOf: fixture))
    for context in [
      try PlaybackSourceContext(.file(fixture)),
      try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))),
    ] {
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let session = await PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
      _ = try await session.prepare(context)
      let display = await backend.displayingAtClock()
      try await session.play()
      let clock = await backend.advancingClock()
      var position = await session.position()
      for _ in 0..<30 where position.timeFraction == nil {
        try await Task.sleep(for: .milliseconds(100))
        position = await session.position()
      }
      clock.cancel()
      display.cancel()
      await session.stop()
      let duration = try XCTUnwrap(position.recordingTime?.duration, "no MMT duration")
      XCTAssertEqual(CMTimeGetSeconds(duration.cmTime), 26.0, accuracy: 0.2)
      XCTAssertEqual(position.recordingTime?.confidence, .estimated)
      XCTAssertNotNil(position.timeFraction)
    }
  }
  func testHTTPRecordingDeliversAudioAndVideo() async throws {
    let server = try HTTPFixtureServer(.range, body: try prefix())
    defer { server.stop() }
    let collected = try await play(
      audio: 50, video: 10,
      source: try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording))))
    XCTAssertGreaterThanOrEqual(collected.video.count, 10)
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }

  /// Some live servers send about 1.25 s of media at once and then nothing for 1.2 s. The
  /// worker's input read waits through each pause; decoding and delivering the video it
  /// already holds meanwhile keeps the 4K picture with the clock instead of dropping
  /// each burst's frames as late. Live input and a recording read through the remote
  /// recording cache take different readers; live DVR buffering does not take MMT.
  func testBurstyHTTPLiveKeepsVideoWithTheClock() async throws {
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let handle = try FileHandle(forReadingFrom: fixture.resolvingSymlinksInPath())
    defer { try? handle.close() }
    // About 3.1 MB per media second.
    let perSecond = 3_095_000
    let data = try XCTUnwrap(try handle.read(upToCount: perSecond * 20))
    let burst = perSecond * 5 / 4
    let buffering = PlaybackBufferConfiguration(
      pastBufferBytes: 64 << 20, futureBufferBytes: 64 << 20)
    for kind in [HTTPRequest.Kind.live, .recording] {
      let server = try HTTPFixtureServer(.persistent, body: data.prefix(perSecond * 3))
      defer { server.stop() }
      let feeder = Task.detached {
        while server.requests.isEmpty, !Task.isCancelled {
          try? await Task.sleep(for: .milliseconds(5))
        }
        var offset = perSecond * 3
        while offset < data.count, !Task.isCancelled {
          try? await Task.sleep(for: .milliseconds(1250))
          let end = min(data.count, offset + burst)
          server.sendLive(data.subdata(in: offset..<end))
          offset = end
        }
      }
      defer { feeder.cancel() }
      let backend = await FakeOutput()
      await OutputActor.run { backend.autoComplete = true }
      let session = await PlaybackSession(
        output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
      let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: kind)))
      _ =
        kind == .live
        ? try await session.prepare(context)
        : try await session.prepare(context, buffering: buffering)
      let display = await backend.displayingAtClock()
      try await session.play()
      let clock = await backend.advancingClock()
      try await Task.sleep(for: .seconds(4))
      let settled = await session.observation()
      try await Task.sleep(for: .seconds(10))
      let observed = await session.observation()
      clock.cancel()
      display.cancel()
      let shown = observed.videoFrames - settled.videoFrames
      let dropped = observed.droppedVideoFrames - settled.droppedVideoFrames
      XCTAssertGreaterThan(
        shown, 500, "\(kind): about 60 frames per second for 10 s, \(observed.state)")
      XCTAssertLessThanOrEqual(
        dropped, shown / 50, "\(kind): late drops \(dropped) of \(shown + dropped)")
      await session.stop()
    }
  }

  func testHTTPLiveDeliversAudioAndVideo() async throws {
    let server = try HTTPFixtureServer(.live, body: try prefix())
    defer { server.stop() }
    let collected = try await play(
      audio: 50, video: 10,
      source: try PlaybackSourceContext(.http(.init(url: server.url, kind: .live))))
    XCTAssertLessThan(
      abs(CMTimeGetSeconds(CMTimeSubtract(collected.audio[0], collected.video[0]))), 1)
  }
}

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
