// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import XCTest

@testable import KirinoPlayer

final class CaptionResolutionTests: XCTestCase {
  func testVideoCaptionsUseScaledSampleGeometry() throws {
    let scaler = try TestVideoScaler(height: 540)
    let sample = try XCTUnwrap(scaler.copy(videoScaleSample()))
    let geometry = try XCTUnwrap(CaptionVideoGeometry.read(sample))
    let resolved = try ready(.video, geometry)
    XCTAssertEqual(resolved.target.pixelWidth, 960)
    XCTAssertEqual(resolved.target.pixelHeight, 540)
  }
  func testDisplayAndFixedRemainExplicitAfterVideoScale() throws {
    let scaler = try TestVideoScaler(height: 540)
    let sample = try XCTUnwrap(scaler.copy(videoScaleSample()))
    let geometry = try XCTUnwrap(CaptionVideoGeometry.read(sample))
    XCTAssertEqual(
      try ready(.display, geometry, size: CGSize(width: 960, height: 540), scale: 2).target
        .pixelWidth, 1920)
    let target = CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)
    XCTAssertEqual(try ready(.fixed(target), geometry).target, target)
  }
  func testScaledSARAndAperturePreservePresentationPlacement() throws {
    let original = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    let scaler = try TestVideoScaler(height: 540)
    let scaled = try XCTUnwrap(scaler.copy(original))
    let before = try XCTUnwrap(CaptionVideoGeometry.read(original))
    let after = try XCTUnwrap(CaptionVideoGeometry.read(scaled))
    let size = CGSize(width: 1000, height: 700)
    for fit in [CaptionFit.fit, .fill] {
      let a = try ready(.video, before, fit: fit)
      let b = try ready(.video, after, fit: fit)
      let first = a.presentation.clip(in: size, raster: CGSize(width: 960, height: 480))
      let second = b.presentation.clip(in: size, raster: CGSize(width: 1080, height: 540))
      XCTAssertEqual(first.minX, second.minX, accuracy: 0.000001)
      XCTAssertEqual(first.minY, second.minY, accuracy: 0.000001)
      XCTAssertEqual(first.width, second.width, accuracy: 0.000001)
      XCTAssertEqual(first.height, second.height, accuracy: 0.000001)
      XCTAssertEqual(
        try ready(.display, before, size: size, fit: fit).target,
        try ready(.display, after, size: size, fit: fit).target)
    }
  }
  private func video(
    _ width: Int = 1920, _ height: Int = 1080, sar: (UInt64, UInt64) = (1, 1),
    aperture: CGRect? = nil
  ) -> CaptionVideoGeometry {
    CaptionVideoGeometry(
      width: width, height: height, aperture: aperture, sarNumerator: sar.0,
      sarDenominator: sar.1)
  }
  private func ready(
    _ mode: CaptionResolution, _ video: CaptionVideoGeometry?, size: CGSize? = nil,
    scale: CGFloat = 2, fit: CaptionFit = .fit
  ) throws -> ResolvedCaptionGeometry {
    let result = CaptionResolutionResolver.resolve(
      resolution: mode, fit: fit, video: video,
      display: size.map { CaptionDisplayGeometry(pointSize: $0, backingScale: scale) })
    guard case .ready(let value) = result else { throw PlaybackFailure.invalidValue }
    return value
  }
  func testVideoAndDisplayPixelsAndFixed() throws {
    XCTAssertEqual(try ready(.video, video()).target.pixelWidth, 1920)
    XCTAssertEqual(try ready(.video, video(1440, 1080, sar: (4, 3))).target.pixelWidth, 1920)
    for scale in [CGFloat(1), 2, 3] {
      let value = try ready(
        .display, video(), size: CGSize(width: 960, height: 540), scale: scale)
      XCTAssertEqual(value.target.pixelWidth, Int32(960 * scale))
      XCTAssertEqual(value.target.pixelHeight, Int32(540 * scale))
    }
    let target = CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)
    XCTAssertEqual(try ready(.fixed(target), nil).target, target)
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .video, fit: .fit, video: nil, display: nil),
      .pending)
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .display, fit: .fit, video: video(), display: nil), .pending)
  }
  func testApertureCropAndNoncentralSARFill() throws {
    let v = video(720, 480, aperture: CGRect(x: 8, y: 0, width: 704, height: 480))
    let a = try ready(.video, v)
    XCTAssertEqual(a.target.pixelWidth, 720)
    let frame = a.presentation.frame(
      in: CGSize(width: 704, height: 480), raster: CGSize(width: 720, height: 480))
    XCTAssertEqual(frame, CGRect(x: -8, y: 0, width: 720, height: 480))
    let asymmetric = video(
      720, 480, sar: (4, 3), aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    for fit in [CaptionFit.fit, .fill] {
      let size = CGSize(width: 900, height: 700)
      let v = try ready(.video, asymmetric, size: size, fit: fit)
      let d = try ready(.display, asymmetric, size: size, scale: 1, fit: fit)
      let vf = v.presentation.frame(in: size, raster: CGSize(width: 960, height: 480))
      XCTAssertEqual(d.target.videoRect.minX, vf.minX.rounded())
      XCTAssertEqual(d.target.videoRect.minY, vf.minY.rounded())
      XCTAssertEqual(d.target.videoRect.width, vf.width.rounded())
      XCTAssertEqual(d.target.videoRect.height, vf.height.rounded())
    }
  }
  func testApertureClipsLetterboxEdgesForBothPolicies() throws {
    let geometry = video(720, 480, aperture: CGRect(x: 8, y: 0, width: 704, height: 480))
    let size = CGSize(width: 1000, height: 480)
    let normal = try ready(.video, geometry)
    XCTAssertEqual(
      normal.presentation.clip(in: size, raster: CGSize(width: 720, height: 480)),
      CGRect(x: 148, y: 0, width: 704, height: 480))
    let display = try ready(.display, geometry, size: size, scale: 1)
    XCTAssertEqual(
      display.presentation.clip(in: size, raster: size),
      CGRect(x: 148, y: 0, width: 704, height: 480))
  }
  func testDisplayRasterFollowsVideoWhenViewportAspectChanges() throws {
    let canvas = CGSize(width: 640, height: 360)
    let viewport = CGSize(width: 640, height: 720)
    let fit = try ready(.display, video(), size: canvas, scale: 1)
    let fill = try ready(.display, video(), size: canvas, scale: 1, fit: .fill)
    let fittedVideo = CGRect(x: 0, y: 180, width: 640, height: 360)
    XCTAssertEqual(fit.presentation.frame(in: viewport, raster: canvas), fittedVideo)
    XCTAssertEqual(fit.presentation.clip(in: viewport, raster: canvas), fittedVideo)
    XCTAssertEqual(
      fill.presentation.frame(in: viewport, raster: canvas),
      CGRect(x: -320, y: 0, width: 1280, height: 720))
    XCTAssertEqual(
      fill.presentation.clip(in: viewport, raster: canvas),
      CGRect(origin: .zero, size: viewport))

    let croppedCanvas = CGSize(width: 1000, height: 480)
    let croppedViewport = CGSize(width: 704, height: 960)
    let croppedVideo = video(720, 480, aperture: CGRect(x: 8, y: 0, width: 704, height: 480))
    let cropped = try ready(.display, croppedVideo, size: croppedCanvas, scale: 1)
    XCTAssertEqual(
      cropped.presentation.frame(in: croppedViewport, raster: croppedCanvas),
      CGRect(x: -148, y: 240, width: 1000, height: 480))
    XCTAssertEqual(
      cropped.presentation.clip(in: croppedViewport, raster: croppedCanvas),
      CGRect(x: 0, y: 240, width: 704, height: 480))
  }
  @MainActor func testOverlayClipsCaptionRegionAtCleanApertureInLetterbox() throws {
    let geometry = try ready(
      .video, video(720, 480, aperture: CGRect(x: 8, y: 0, width: 704, height: 480)))
    let context = try XCTUnwrap(
      CGContext(
        data: nil, width: 1, height: 1, bitsPerComponent: 8, bytesPerRow: 4,
        space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    let raster = try XCTUnwrap(context.makeImage())
    let image = CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 720, height: 480),
      regions: [.init(rect: CGRect(x: 0, y: 0, width: 720, height: 480), image: raster)])
    let overlay = CaptionOverlay()
    overlay.clear(generation: 1)
    overlay.present(image, at: .invalid, generation: 1, presentation: geometry.presentation)
    overlay.layout(in: CGRect(x: 0, y: 0, width: 1000, height: 480))
    let clip = try XCTUnwrap(overlay.layer.sublayers?.first)
    XCTAssertTrue(clip.masksToBounds)
    XCTAssertEqual(clip.frame, CGRect(x: 148, y: 0, width: 704, height: 480))
    XCTAssertEqual(clip.sublayers?.first?.frame, CGRect(x: -8, y: 0, width: 720, height: 480))
  }
  @MainActor func testOverlayReusesRegionLayersOnBoundsChange() throws {
    let context = try XCTUnwrap(
      CGContext(
        data: nil, width: 1, height: 1, bitsPerComponent: 8, bytesPerRow: 4,
        space: CGColorSpaceCreateDeviceRGB(),
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    let raster = try XCTUnwrap(context.makeImage())
    let image = CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 400, height: 200),
      regions: [.init(rect: CGRect(x: 40, y: 100, width: 80, height: 20), image: raster)])
    let overlay = CaptionOverlay()
    overlay.present(image, at: .invalid, generation: 0)
    overlay.layout(in: CGRect(x: 0, y: 0, width: 400, height: 200))
    let region = try XCTUnwrap(overlay.layer.sublayers?.first?.sublayers?.first)
    overlay.layout(in: CGRect(x: 0, y: 0, width: 600, height: 300))
    XCTAssertTrue(overlay.layer.sublayers?.first?.sublayers?.first === region)
    XCTAssertEqual(region.frame, CGRect(x: 60, y: 150, width: 120, height: 30))
  }
  func testRoundingLimitsAndResize() throws {
    let a = try ready(.video, video(5, 2, sar: (3, 2)), size: CGSize(width: 20, height: 20))
    let b = try ready(.video, video(5, 2, sar: (3, 2)), size: CGSize(width: 40, height: 10))
    XCTAssertEqual(a.target.pixelWidth, 8)
    XCTAssertEqual(a.target, b.target)
    XCTAssertEqual(
      try ready(.display, video(), size: CGSize(width: 20.25, height: 10.25)).target
        .pixelWidth, 41)
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .video, fit: .fit, video: video(8193), display: nil, oversize: .fail),
      .failed(.limit))
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .video, fit: .fit, video: video(8192, 4321), display: nil,
        oversize: .fail),
      .failed(.limit))
    XCTAssertEqual(try ready(.video, video(7680, 4320)).target.pixelWidth, 7680)
    // A 4K display scaled to 2560 × 1440 points renders at 5120 × 2880 pixels.
    XCTAssertEqual(
      try ready(.display, video(7680, 4320), size: CGSize(width: 2560, height: 1440)).target
        .pixelWidth, 5120)
  }
  func testOversizedRasterReducesOrFails() throws {
    func resolve(_ resolution: CaptionResolution, _ oversize: CaptionOversize, size: CGSize? = nil)
      -> CaptionResolutionAvailability
    {
      CaptionResolutionResolver.resolve(
        resolution: resolution, fit: .fit, video: video(15360, 8640),
        display: size.map { CaptionDisplayGeometry(pointSize: $0, backingScale: 2) },
        oversize: oversize)
    }
    guard case .ready(let reduced) = resolve(.video, .reduce) else { return XCTFail("video") }
    // 15360 × 8640 is reduced to the 8192 × 4320 pixel budget at 16:9: 7931 × 4461.
    XCTAssertEqual(reduced.target.pixelWidth, 7931)
    XCTAssertEqual(reduced.target.pixelHeight, 4461)
    XCTAssertTrue(reduced.target.isValid)
    XCTAssertEqual(resolve(.video, .fail), .failed(.limit))
    guard
      case .ready(let shown) = resolve(.display, .reduce, size: CGSize(width: 5000, height: 2000))
    else { return XCTFail("display") }
    let target = shown.target
    XCTAssertLessThanOrEqual(Int(target.pixelWidth), 8192)
    XCTAssertLessThanOrEqual(Int(target.pixelWidth) * Int(target.pixelHeight), 8192 * 4320)
    XCTAssertEqual(
      Double(target.pixelWidth) / Double(target.pixelHeight), 2.5, accuracy: 0.01,
      "the reduced canvas keeps the display's aspect ratio")
    XCTAssertTrue(target.isValid)
    XCTAssertLessThanOrEqual(target.videoRect.maxX, CGFloat(target.pixelWidth))
    XCTAssertEqual(
      resolve(.display, .fail, size: CGSize(width: 5000, height: 2000)), .failed(.limit))
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .fixed(.init(pixelWidth: 9000, pixelHeight: 100)), fit: .fit,
        video: nil, display: nil, oversize: .reduce),
      .failed(.limit), "a fixed target is never reduced")
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .video, fit: .fit, video: video(sar: (0, 1)), display: nil),
      .failed(.unsupported))
    XCTAssertEqual(
      CaptionResolutionResolver.resolve(
        resolution: .display, fit: .fit, video: video(),
        display: .init(
          pointSize: CGSize(width: CGFloat.infinity, height: 1), backingScale: 2)),
      .failed(.unsupported))
  }
}

extension CaptionResolutionTests {
  func testPresentationMetadataRejectsFutureAndSurvivesTrimWithoutSurface() throws {
    let source = PlaybackSourceID(value: 9)
    let track = PlaybackTrackID(sourceID: source, value: 1)
    func media(_ seconds: Int64, revision: UInt64 = 2, generation: UInt64 = 3) throws
      -> OwnedMedia
    {
      OwnedMedia(
        sample: try SyntheticSamples.video(at: CMTime(value: seconds, timescale: 1)),
        kind: .video,
        trackID: track, nativeEpoch: 4, formatID: 1, bytes: 64 * 48 * 4,
        videoRevision: revision,
        workerGeneration: generation)
    }
    var history = MediaEvidenceHistory(maxRecordsPerKind: 4)
    history.append(try media(1), epoch: 6)
    history.append(try media(5), epoch: 6)
    XCTAssertNil(
      history.captionVideo(
        at: .zero, source: source, generation: 3, nativeEpoch: 4, videoRevision: 2))
    XCTAssertEqual(
      history.captionVideo(
        at: CMTime(value: 2, timescale: 1), source: source, generation: 3, nativeEpoch: 4,
        videoRevision: 2)?.pts, CMTime(value: 1, timescale: 1))
    history.trim(at: CMTime(value: 3, timescale: 1))
    XCTAssertEqual(history.records.count, 2)
    XCTAssertEqual(
      history.captionVideo(
        at: CMTime(value: 3, timescale: 1), source: source, generation: 3, nativeEpoch: 4,
        videoRevision: 2)?.geometry.width, 64)
    XCTAssertNil(
      history.captionVideo(
        at: CMTime(value: 3, timescale: 1), source: source, generation: 3, nativeEpoch: 4,
        videoRevision: 3))
    XCTAssertNil(
      history.captionVideo(
        at: CMTime(value: 3, timescale: 1), source: .init(value: 10), generation: 3,
        nativeEpoch: 4,
        videoRevision: 2))
    history.removeVideo()
    XCTAssertNil(
      history.captionVideo(
        at: CMTime(value: 3, timescale: 1), source: source, generation: 3, nativeEpoch: 4,
        videoRevision: 2))
  }
  func testGeometryDoesNotRequireExportColorMetadata() throws {
    let sample = try ImageSamples.video()
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, kCVImageBufferPixelAspectRatioKey,
      [
        kCVImageBufferPixelAspectRatioHorizontalSpacingKey: 4,
        kCVImageBufferPixelAspectRatioVerticalSpacingKey: 3,
      ] as CFDictionary, .shouldPropagate)
    CVBufferSetAttachment(
      pixel, "org.libkirino.video-format" as CFString,
      ["matrix": 8] as CFDictionary, .shouldPropagate)
    XCTAssertThrowsError(try ImageVideoMetadata.resolveColor(sample)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .unsupportedColorMetadata)
    }
    let geometry = try XCTUnwrap(CaptionVideoGeometry.read(sample))
    XCTAssertEqual(geometry.sarNumerator, 4)
    XCTAssertEqual(geometry.width, 64)
  }

  func testDeferredCaptionRequestKeepsItsFormatAfterHistoryTrim() throws {
    let source = PlaybackSourceID(value: 9)
    let track = PlaybackTrackID(sourceID: source, value: 1)
    let scope = CaptionScope(generation: 3, revision: 5)
    var history = OutputHistory(maxFrames: 4, maxBytes: 100000)
    weak var first: OwnedMedia?
    var evidence = MediaEvidenceHistory(maxRecordsPerKind: 8)
    weak var second: OwnedMedia?
    do {
      let media = OwnedMedia(
        sample: try SyntheticSamples.video(at: CMTime(value: 1, timescale: 1)),
        kind: .video, trackID: track, nativeEpoch: 4, formatID: 1, bytes: 64 * 48 * 4,
        videoRevision: 2, workerGeneration: 3)
      first = media
      history.append(media)
      evidence.append(media, epoch: 6)
    }
    do {
      let sample = try SyntheticSamples.video(at: CMTime(value: 2, timescale: 1))
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
      CVBufferSetAttachment(
        pixel, kCVImageBufferPixelAspectRatioKey,
        [
          kCVImageBufferPixelAspectRatioHorizontalSpacingKey: 2,
          kCVImageBufferPixelAspectRatioVerticalSpacingKey: 1,
        ] as CFDictionary, .shouldPropagate)
      let media = OwnedMedia(
        sample: sample, kind: .video, trackID: track, nativeEpoch: 4,
        formatID: 2, bytes: 64 * 48 * 4, videoRevision: 2, workerGeneration: 3)
      second = media
      history.append(media)
      evidence.append(media, epoch: 6)
    }
    func request(_ value: Int64) -> PlaybackSession.CaptionClockRequest {
      PlaybackSession.CaptionClockRequest(
        position: PlaybackTime(value: value, timescale: 2, epoch: 6), source: source,
        scope: scope, nativeEpoch: 4, videoRevision: 2, history: evidence)
    }
    let beforeFirst = request(1)
    let beforeChange = request(3)
    let afterChange = request(5)
    history.trim(at: CMTime(value: 3, timescale: 1))
    evidence.trim(at: CMTime(value: 3, timescale: 1))
    XCTAssertTrue(history.samples.isEmpty)
    XCTAssertNil(first)
    XCTAssertNil(second)
    XCTAssertNil(beforeFirst.video)
    XCTAssertNil(
      evidence.captionVideo(
        at: beforeChange.position.cmTime, source: source, generation: 3,
        nativeEpoch: 4, videoRevision: 2))
    XCTAssertEqual(try ready(.video, beforeChange.video).target.pixelWidth, 64)
    XCTAssertEqual(try ready(.video, afterChange.video).target.pixelWidth, 128)
    XCTAssertTrue(
      beforeChange.matches(scope: scope, epoch: 6, nativeEpoch: 4, videoRevision: 2))
    XCTAssertFalse(
      beforeChange.matches(
        scope: .init(generation: 4, revision: 5), epoch: 6, nativeEpoch: 4,
        videoRevision: 2))
    XCTAssertFalse(
      beforeChange.matches(
        scope: .init(generation: 3, revision: 6), epoch: 6, nativeEpoch: 4,
        videoRevision: 2))
    XCTAssertFalse(
      beforeChange.matches(scope: scope, epoch: 7, nativeEpoch: 4, videoRevision: 2))
    XCTAssertFalse(
      beforeChange.matches(scope: scope, epoch: 6, nativeEpoch: 5, videoRevision: 2))
    XCTAssertFalse(
      beforeChange.matches(scope: scope, epoch: 6, nativeEpoch: 4, videoRevision: 3))
  }
}

extension CaptionResolutionTests {
  @OutputActor func testPausedVideoDisableClearsSourceSizedCaption() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-two-planes.ts"))))
    try await session.play()
    let end = ContinuousClock.now + .seconds(3)
    while !worker.hasReachedEnd && ContinuousClock.now < end { await Task.yield() }
    backend.currentTime = CMTime(value: 1600, timescale: 1000)
    _ = await session.pump()
    var snapshot = await session.captionInformation()
    var deadline = ContinuousClock.now + .seconds(3)
    while snapshot.caption.image == nil && ContinuousClock.now < deadline {
      await Task.yield()
      snapshot = await session.captionInformation()
    }
    XCTAssertNotNil(snapshot.caption.image)
    await session.pause()
    inputAssertEqual(await session.state, .paused)
    try await session.selectVideo(.disabled)
    deadline = ContinuousClock.now + .seconds(2)
    repeat {
      await Task.yield()
      snapshot = await session.captionInformation()
    } while snapshot.caption.image != nil && ContinuousClock.now < deadline
    XCTAssertNil(snapshot.image)
    XCTAssertEqual(snapshot.caption.state, .pending)
    XCTAssertEqual(snapshot.superimpose.state, .pending)
    inputAssertEqual(await session.state, .paused)
    try await session.setCaptionResolution(.fixed(.init(pixelWidth: 960, pixelHeight: 540)))
    deadline = ContinuousClock.now + .seconds(2)
    repeat {
      await Task.yield()
      snapshot = await session.captionInformation()
    } while snapshot.caption.image == nil && ContinuousClock.now < deadline
    XCTAssertNotNil(snapshot.caption.image)
    inputAssertEqual(await session.state, .paused)
    await session.stop()
  }

  @OutputActor func testSessionPolicyPendingFailureAndRecoveryClearsBothPlanes() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    var admitted: [(CMTime, CaptionVideoGeometry)] = []
    backend.onVideoSample = { sample in
      if let geometry = CaptionVideoGeometry.read(sample) {
        admitted.append((CMSampleBufferGetPresentationTimeStamp(sample), geometry))
      }
    }
    let worker = MediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-two-planes.ts"))))
    try await session.play()
    let end = ContinuousClock.now + .seconds(3)
    while !worker.hasReachedEnd && ContinuousClock.now < end { await Task.yield() }
    backend.currentTime = CMTime(value: 3000, timescale: 1000)
    _ = await session.pump()
    let source = try XCTUnwrap(
      admitted.filter { CMTimeCompare($0.0, backend.currentTime) <= 0 }.max {
        CMTimeCompare($0.0, $1.0) < 0
      }?.1)
    let expected = try ready(.video, source).target
    var automatic = await session.captionInformation()
    let automaticDeadline = ContinuousClock.now + .seconds(3)
    while automatic.caption.image?.size
      != CGSize(width: Int(expected.pixelWidth), height: Int(expected.pixelHeight))
      && ContinuousClock.now < automaticDeadline
    {
      await Task.yield()
      automatic = await session.captionInformation()
    }
    inputAssertEqual(await session.captionResolution, .video)
    XCTAssertEqual(
      automatic.caption.image?.size,
      CGSize(width: Int(expected.pixelWidth), height: Int(expected.pixelHeight)))
    try await session.setCaptionResolution(.fixed(.init(pixelWidth: 960, pixelHeight: 540)))
    var value = await session.captionInformation()
    var deadline = ContinuousClock.now + .seconds(3)
    while value.caption.image == nil || value.superimpose.image == nil,
      ContinuousClock.now < deadline
    {
      await Task.yield()
      value = await session.captionInformation()
    }
    XCTAssertNotNil(value.caption.image)
    try await session.setCaptionResolution(.display)
    deadline = ContinuousClock.now + .seconds(2)
    repeat {
      await Task.yield()
      value = await session.captionInformation()
    } while (value.caption.state != .pending || value.superimpose.state != .pending)
      && ContinuousClock.now < deadline
    XCTAssertEqual(value.caption.state, .pending)
    XCTAssertNil(value.image)
    let token = session.captionDisplayRegistration.reserve()
    await session.updateCaptionDisplay(
      token: token, sequence: 1,
      geometry: .init(pointSize: CGSize(width: 900, height: 500), backingScale: 2))
    deadline = ContinuousClock.now + .seconds(3)
    repeat {
      await Task.yield()
      value = await session.captionInformation()
    } while value.caption.image?.size != CGSize(width: 1800, height: 1000)
      && ContinuousClock.now < deadline
    XCTAssertEqual(value.caption.image?.size, CGSize(width: 1800, height: 1000))
    await session.updateCaptionDisplay(
      token: token, sequence: 2,
      geometry: .init(pointSize: CGSize(width: 10000, height: 500), backingScale: 2))
    deadline = ContinuousClock.now + .seconds(2)
    repeat {
      await Task.yield()
      value = await session.captionInformation()
    } while value.caption.image?.size != CGSize(width: 8192, height: 409)
      && ContinuousClock.now < deadline
    XCTAssertEqual(
      value.caption.image?.size, CGSize(width: 8192, height: 409),
      "an oversized display raster is reduced by default")
    await session.setCaptionOversize(.fail)
    deadline = ContinuousClock.now + .seconds(2)
    repeat {
      await Task.yield()
      value = await session.captionInformation()
    } while value.caption.state != .failed && ContinuousClock.now < deadline
    XCTAssertEqual(value.caption.failure, .limit)
    XCTAssertNil(value.image)
    XCTAssertNil(value.superimpose.image)
    await session.updateCaptionDisplay(
      token: token, sequence: 3,
      geometry: .init(pointSize: CGSize(width: 960, height: 540), backingScale: 1))
    deadline = ContinuousClock.now + .seconds(3)
    repeat {
      await Task.yield()
      value = await session.captionInformation()
    } while value.caption.image?.size != CGSize(width: 960, height: 540)
      && ContinuousClock.now < deadline
    XCTAssertEqual(value.caption.image?.size, CGSize(width: 960, height: 540))
    do {
      try await session.setCaptionResolution(.fixed(.init(pixelWidth: 0, pixelHeight: 0)))
      XCTFail("invalid fixed setting accepted")
    } catch {}
    inputAssertEqual(await session.captionResolution, .display)
    await session.stop()
  }
}

extension CaptionResolutionTests {
  @OutputActor func testNormalResolutionDoesNotAdvancePiPPresentationScope() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let worker = FakeMediaWorker()
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let pip = await session.captionInformation(output: .pictureInPicture)
    try await session.setCaptionResolution(.fixed(.init(pixelWidth: 960, pixelHeight: 540)))
    var normal = await session.captionInformation()
    let deadline = ContinuousClock.now + .seconds(2)
    while normal.scope.revision == pip.scope.revision && ContinuousClock.now < deadline {
      await Task.yield()
      normal = await session.captionInformation()
    }
    XCTAssertNotEqual(normal.scope.revision, pip.scope.revision)
    let unchanged = await session.captionInformation(output: .pictureInPicture)
    XCTAssertEqual(unchanged.scope, pip.scope)
    await session.stop()
  }
}
