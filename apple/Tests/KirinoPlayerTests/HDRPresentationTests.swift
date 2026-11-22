// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import QuartzCore
import XCTest

@testable import KirinoPlayer

/// Follows BT.2020/HLG video through the presentation outputs: PiP composition, the
/// minimum-height scaler, image capture and the SDR display mapping. HLG keeps its colour
/// description and HDR static metadata on every derived HLG sample, captions are placed at
/// the BT.2408 reference white, and the fixed SDR curve is applied once at most.
final class HDRPresentationTests: XCTestCase, @unchecked Sendable {
  /// BT.2408 reference white (203 cd/m² on a 1000 cd/m² display) is the 75% HLG signal.
  private static let referenceWhiteSignal = 0.75

  private var identity: PresentationIdentity {
    let source = PlaybackSourceID(value: 7)
    return PresentationIdentity(
      scope: PresentationScope(sourceID: source, generation: 1, epoch: 0),
      nativeEpoch: 0,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: PlaybackTrackID(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
  }
  private func captions(_ image: CaptionImage?) -> AppliedCaptionSnapshot {
    AppliedCaptionSnapshot(
      scope: CaptionScope(generation: 1, revision: 1), sequence: 1, image: image,
      position: .invalid)
  }
  /// An opaque white caption covering `rect` of a `canvas`-sized caption image.
  private func white(canvas: CGSize, rect: CGRect) throws -> CaptionImage {
    let width = Int(rect.width)
    let height = Int(rect.height)
    let bytes = Data(repeating: 255, count: width * height * 4)
    let image = try XCTUnwrap(
      CGImage(
        width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
        bytesPerRow: width * 4, space: XCTUnwrap(CGColorSpace(name: CGColorSpace.sRGB)),
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: XCTUnwrap(CGDataProvider(data: bytes as CFData)), decode: nil,
        shouldInterpolate: false, intent: .defaultIntent))
    return CaptionImage(
      start: .invalid, end: .invalid, size: canvas, regions: [.init(rect: rect, image: image)])
  }
  private func whiteCode(full: Bool) -> Int {
    Int((full ? Self.referenceWhiteSignal * 1023 : 64 + Self.referenceWhiteSignal * 876).rounded())
  }

  // MARK: PiP composition

  func testPiPCaptionWhiteIsHLGReferenceWhiteInVideoAndFullRangeP010() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    for full in [false, true] {
      let source = try HLGSamples.sample(width: 64, height: 48, full: full)
      let result = try await compositor.compose(
        sample: source, identity: identity,
        captions: captions(
          white(
            canvas: CGSize(width: 64, height: 48),
            rect: CGRect(x: 0, y: 0, width: 64, height: 24))))
      let input = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
      let output = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
      XCTAssertFalse(output === input, "a caption is burned into a copy")
      XCTAssertEqual(
        CVPixelBufferGetPixelFormatType(output), CVPixelBufferGetPixelFormatType(input),
        "PiP keeps 10-bit \(full ? "full" : "video") range")
      HLGSamples.assertHLG(result.sample, "full=\(full)")
      XCTAssertEqual(
        CMSampleBufferGetPresentationTimeStamp(result.sample),
        CMSampleBufferGetPresentationTimeStamp(source))
      XCTAssertEqual(CMSampleBufferGetDuration(result.sample), CMSampleBufferGetDuration(source))
      let luma = try YUVReference.codes(result.sample, plane: 0, depth: 10)
      let white = whiteCode(full: full)
      for y in 0..<48 {
        for x in [0, 31, 63] {
          XCTAssertLessThanOrEqual(
            abs(luma[y * 64 + x] - (y < 24 ? white : 400)), 1,
            "full=\(full) x=\(x) y=\(y)")
        }
      }
      XCTAssertTrue(
        try YUVReference.codes(result.sample, plane: 1, depth: 10).allSatisfy {
          abs($0 - 512) <= 1
        }, "white carries no colour difference")
      XCTAssertTrue(
        try YUVReference.codes(source, plane: 0, depth: 10).allSatisfy { $0 == 400 },
        "the decoded sample is not written")
      HLGSamples.assertHLG(source, "source full=\(full)")
    }
  }

  func testCaptionlessPiPFrameIsTheDecodedHLGPicture() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let source = try HLGSamples.sample()
    let result = try await compositor.compose(
      sample: source, identity: identity, captions: captions(nil))
    XCTAssertTrue(
      CMSampleBufferGetImageBuffer(result.sample) === CMSampleBufferGetImageBuffer(source))
    HLGSamples.assertHLG(result.sample)
  }

  @OutputActor func testPiPBranchBurnsTheCurrentCaptionIntoHLGWithoutExceedingReferenceWhite()
    async throws
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    try XCTSkipUnless(
      FileManager.default.fileExists(
        atPath: root.appendingPathComponent(".local/fixtures/p5-two-planes.ts").path),
      "caption fixture missing")
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let backend = FakeOutput()
    backend.autoComplete = true
    var shown: CMSampleBuffer?
    backend.onPiPVideoSample = {
      shown = $0
      backend.pipDisplayedSample = $0
    }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 8))
    let coordinator = CaptionCoordinator(apply: { _ in })
    let branch = PiPVideoBranch(output: output, captions: coordinator)
    await branch.setEnabled(true)
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: 4, epoch: 8)
    let captionScope = CaptionScope(generation: 4, revision: 0)
    let sample = try HLGSamples.sample(
      width: 960, height: 540, pts: CMTime(value: 3000, timescale: 1000))
    let component = try XCTUnwrap(catalog.tracks.first { $0.captionPlane == .caption }?.id)
    let document = try XCTUnwrap(
      timeline.select(
        component: component, plane: .caption,
        at: PlaybackTime(value: 3000, timescale: 1000, epoch: 8),
        settings: CaptionSettings(), revision: 0))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    let media = OwnedMedia(
      sample: sample, kind: .video,
      trackID: PlaybackTrackID(sourceID: catalog.sourceID, value: 88),
      nativeEpoch: document.nativeEpoch, formatID: 1,
      bytes: CVPixelBufferGetDataSize(pixel), videoRevision: 0, workerGeneration: 4,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0))
    await branch.offer(
      media, scope: scope, captionScope: captionScope, timeline: timeline, catalog: catalog)
    let deadline = ContinuousClock.now + .seconds(3)
    while shown == nil, ContinuousClock.now < deadline {
      await branch.pump()
      try await Task.sleep(for: .milliseconds(2))
    }
    let frame = try XCTUnwrap(shown, "PiP received a frame")
    await branch.pump()
    let receipt = await coordinator.information(output: .pictureInPicture, scope: captionScope)
    XCTAssertNotNil(receipt.image, "the current caption was applied to PiP")
    XCTAssertFalse(CMSampleBufferGetImageBuffer(frame) === pixel)
    XCTAssertEqual(
      CMSampleBufferGetImageBuffer(frame).map(CVPixelBufferGetPixelFormatType),
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
    HLGSamples.assertHLG(frame)
    let luma = try YUVReference.codes(frame, plane: 0, depth: 10)
    XCTAssertTrue(luma.contains { $0 > 400 }, "caption pixels were burned in")
    XCTAssertLessThanOrEqual(
      luma.max() ?? 0, whiteCode(full: false) + 1,
      "caption white stays at the reference white, not the HLG peak")

    let (capture, _) = try await branch.capture(
      .init(framePolicy: .displayedOnly), scope: scope,
      nativeEpoch: media.nativeEpoch, track: media.trackID, selection: media.videoRevision)
    XCTAssertEqual(capture.captionStatus, .applied)
    XCTAssertNotNil(capture.captions?.image)
    XCTAssertEqual(
      try YUVReference.codes(capture.video.sample, plane: 0, depth: 10),
      try YUVReference.codes(sample, plane: 0, depth: 10))
    let (videoOnly, _) = try await branch.capture(
      .init(includeCaptions: false), scope: scope,
      nativeEpoch: media.nativeEpoch, track: media.trackID, selection: media.videoRevision)
    XCTAssertEqual(videoOnly.captionStatus, .notRequested)
    XCTAssertNil(videoOnly.captions)
  }

  // MARK: Minimum-height scaling

  func testUpscaledHLGKeepsOriginMetadataAndCaptionsFollowScaledGeometry() async throws {
    let source = try HLGSamples.sample(width: 320, height: 180)
    let scaler = try TestVideoScaler(height: 540)
    let scaled = try XCTUnwrap(scaler.copy(source))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(scaled))
    XCTAssertEqual([CVPixelBufferGetWidth(pixel), CVPixelBufferGetHeight(pixel)], [960, 540])
    XCTAssertEqual(
      CVPixelBufferGetPixelFormatType(pixel), kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
    HLGSamples.assertHLG(scaled, "scaled")
    func assertOrigin(_ sample: CMSampleBuffer, _ message: String) {
      var origin = KirinoAppleVideoSourceMetadata()
      XCTAssertEqual(kirino_apple_video_source_metadata(sample, &origin), KIRINO_OK, message)
      XCTAssertEqual([origin.video.width, origin.video.height], [320, 180], message)
      XCTAssertEqual(origin.video.color_primaries, 9, message)
      XCTAssertEqual(origin.video.transfer_characteristics, 18, message)
      XCTAssertEqual(origin.video.matrix_coefficients, 9, message)
      XCTAssertEqual(origin.video.color_range, 1, message)
    }
    assertOrigin(scaled, "scaled")

    let compositor = try await YUVCaptionCompositor.make()
    let result = try await compositor.compose(
      sample: scaled, identity: identity,
      captions: captions(
        white(
          canvas: CGSize(width: 960, height: 540),
          rect: CGRect(x: 0, y: 0, width: 480, height: 270))))
    HLGSamples.assertHLG(result.sample, "composited")
    assertOrigin(result.sample, "composited")
    let luma = try YUVReference.codes(result.sample, plane: 0, depth: 10)
    XCTAssertEqual(luma.count, 960 * 540)
    let white = whiteCode(full: false)
    var misplaced = 0
    for y in stride(from: 0, to: 540, by: 3) {
      for x in stride(from: 0, to: 960, by: 3) {
        let expected = x < 480 && y < 270 ? white : 400
        if abs(luma[y * 960 + x] - expected) > 1 { misplaced += 1 }
      }
    }
    XCTAssertEqual(misplaced, 0, "the caption covers the scaled frame's top-left quarter")
  }

  // MARK: SDR mapping happens once

  func testSDRDisplayMappingIsTheOnlyStepThatLeavesHLG() async throws {
    let source = try HLGSamples.sample(luma: 721)
    let converter = SDRDisplayConverter(maxBytes: 64 << 20)
    let mapped = try await converter.convert(DisplaySample(sample: source)).sample
    XCTAssertEqual(
      HLGSamples.string(mapped, kCVImageBufferTransferFunctionKey),
      kCVImageBufferTransferFunction_sRGB as String)
    XCTAssertEqual(
      HLGSamples.string(mapped, kCVImageBufferColorPrimariesKey),
      kCVImageBufferColorPrimaries_ITU_R_709_2 as String)
    XCTAssertNil(
      HLGSamples.data(mapped, kCVImageBufferMasteringDisplayColorVolumeKey),
      "SDR output does not claim the HLG mastering display")
    XCTAssertNil(HLGSamples.data(mapped, kCVImageBufferContentLightLevelInfoKey))
    HLGSamples.assertHLG(source, "the displayed HLG sample is kept for PiP and capture")
  }

  private func observed(_ sample: CMSampleBuffer) throws -> DisplayImageSource {
    try ImageCapture.copy(
      ObservedVideo(
        pixelBuffer: XCTUnwrap(CMSampleBufferGetImageBuffer(sample)), sample: sample,
        identity: identity, output: .normal,
        stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10)),
      captions: nil, budget: PresentationBudget())
  }
  private func centerRGB(_ image: CGImage) throws -> [Int] {
    var pixels = [UInt8](repeating: 0, count: image.width * image.height * 4)
    try pixels.withUnsafeMutableBytes { bytes in
      let context = try XCTUnwrap(
        CGContext(
          data: bytes.baseAddress, width: image.width, height: image.height,
          bitsPerComponent: 8, bytesPerRow: image.width * 4,
          space: XCTUnwrap(CGColorSpace(name: CGColorSpace.sRGB)),
          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
      context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
    }
    let center = (image.height / 2 * image.width + image.width / 2) * 4
    return (0..<3).map { Int(pixels[center + $0]) }
  }

  func testCaptureOfADisplayMappedFrameIsNotMappedAgain() async throws {
    let source = try HLGSamples.sample(luma: 721)
    let request = ImageCaptureRequest(hdrVideo: .sdr(nil))
    let direct = try ImageCapture.render(observed(source), request: request)
    XCTAssertEqual(direct.metadata.outputColor, .sRGBMappedFromHLG)
    let mapped = try await SDRDisplayConverter(maxBytes: 64 << 20)
      .convert(DisplaySample(sample: source)).sample
    let again = try ImageCapture.render(observed(mapped), request: request)
    XCTAssertEqual(again.metadata.outputColor, .sRGB, "a mapped frame is SDR, not HLG")
    let expected = try centerRGB(direct.image)
    for (channel, (value, reference)) in zip(try centerRGB(again.image), expected).enumerated() {
      // Mapping 75% HLG once gives 243; mapping its result again would give about 253.
      XCTAssertLessThanOrEqual(abs(value - reference), 3, "channel \(channel)")
    }
    let original = try ImageCapture.render(
      observed(source), request: .init(hdrVideo: .preserve(nil)))
    XCTAssertEqual(original.metadata.outputColor, .hlg, "the source still captures as HLG")
  }

  @OutputActor func testNormalOutputMapsHLGOnceAndPiPReceivesComposedHLGUnmapped() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    var normal: [CMSampleBuffer] = []
    var pip: [CMSampleBuffer] = []
    backend.onVideoSample = { normal.append($0) }
    backend.onPiPVideoSample = { pip.append($0) }
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.flush(at: .zero, epoch: 1))
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))

    let source = try HLGSamples.sample(luma: 721)
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 1, revision: 0), .accepted)
    let mapped = try XCTUnwrap(normal.last)
    XCTAssertFalse(mapped === source)
    XCTAssertEqual(
      HLGSamples.string(mapped, kCVImageBufferTransferFunctionKey),
      kCVImageBufferTransferFunction_sRGB as String, "HLG reaches an SDR screen mapped")
    let mappedLuma = try YUVReference.codes(mapped, plane: 0, depth: 8)

    inputAssertEqual(await output.enqueueNormalVideo(mapped, epoch: 1, revision: 0), .accepted)
    XCTAssertTrue(try XCTUnwrap(normal.last) === mapped, "a mapped sample is not mapped again")
    XCTAssertEqual(try YUVReference.codes(mapped, plane: 0, depth: 8), mappedLuma)

    let compositor = try await YUVCaptionCompositor.make()
    let composed = try await compositor.compose(
      sample: HLGSamples.sample(luma: 721), identity: identity,
      captions: captions(
        white(
          canvas: CGSize(width: 64, height: 48), rect: CGRect(x: 0, y: 0, width: 64, height: 48))))
    XCTAssertEqual(
      output.enqueueVideo(composed.sample, output: .pictureInPicture, epoch: 1), .accepted)
    let shown = try XCTUnwrap(pip.last)
    XCTAssertTrue(shown === composed.sample, "PiP gets the composed frame itself")
    HLGSamples.assertHLG(shown)
    XCTAssertTrue(
      try YUVReference.codes(shown, plane: 0, depth: 10).allSatisfy {
        abs($0 - whiteCode(full: false)) <= 1
      }, "the composed caption white is not tone mapped")
  }

  private func captionRaster() throws -> CGImage {
    let context = try XCTUnwrap(
      CGContext(
        data: nil, width: 2, height: 1, bitsPerComponent: 8, bytesPerRow: 8,
        space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    context.setFillColor(red: 1, green: 1, blue: 1, alpha: 1)
    context.fill(CGRect(x: 0, y: 0, width: 1, height: 1))
    context.setFillColor(red: 0, green: 0, blue: 0, alpha: 1)
    context.fill(CGRect(x: 1, y: 0, width: 1, height: 1))
    return try XCTUnwrap(context.makeImage())
  }

  @MainActor func testHDRCaptionGainScalesWhiteAndKeepsBlackAndAlpha() throws {
    let image = try XCTUnwrap(CaptionOverlay.extended(try captionRaster(), gain: 1.5))
    let data = try XCTUnwrap(image.dataProvider?.data as Data?)
    let pixels = data.withUnsafeBytes { Array($0.bindMemory(to: Float16.self)) }
    XCTAssertEqual(image.colorSpace?.name, CGColorSpace.extendedLinearSRGB)
    let first = Array(pixels[0..<4])
    let second = Array(pixels[4..<8])
    let (white, black) = first[0] > second[0] ? (first, second) : (second, first)
    XCTAssertEqual(Double(white[0]), 1.5, accuracy: 0.01)
    XCTAssertEqual(Double(white[3]), 1, accuracy: 0.01)
    XCTAssertEqual(Double(black[0]), 0, accuracy: 0.01)
    XCTAssertEqual(Double(black[3]), 1, accuracy: 0.01)
  }

  @MainActor func testOverlayUsesHDRContentsOnlyWhileAGainIsSet() throws {
    let raster = try captionRaster()
    let image = CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 2, height: 1),
      regions: [.init(rect: CGRect(x: 0, y: 0, width: 2, height: 1), image: raster)])
    let overlay = CaptionOverlay()
    overlay.clear(generation: 1)
    overlay.present(image, at: .invalid, generation: 1)
    overlay.layout(in: CGRect(x: 0, y: 0, width: 2, height: 1))
    func child() throws -> CALayer {
      try XCTUnwrap(overlay.layer.sublayers?.first?.sublayers?.first)
    }
    XCTAssertFalse(try child().wantsExtendedDynamicRangeContent)
    XCTAssertTrue(try child().contents as! CGImage === raster, "SDR keeps the raster")
    overlay.setHDRGain(1.5)
    XCTAssertTrue(try child().wantsExtendedDynamicRangeContent)
    XCTAssertEqual(
      (try child().contents as! CGImage).colorSpace?.name, CGColorSpace.extendedLinearSRGB)
    overlay.setHDRGain(nil)
    XCTAssertFalse(try child().wantsExtendedDynamicRangeContent)
    XCTAssertTrue(try child().contents as! CGImage === raster)
  }

  func testSessionBrightensCaptionsOnlyForHLGOnAnHDRScreen() async throws {
    let fixture = MMTPlaybackTests.fixtureURL
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let overlay = await session.captionOverlay
    func gain(becomes expected: Double?) async throws {
      for _ in 0..<300 where await overlay.hdrGain != expected {
        try await Task.sleep(for: .milliseconds(20))
      }
      let actual = await overlay.hdrGain
      XCTAssertEqual(actual, expected)
    }
    let token = session.captionDisplayRegistration.reserve()
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    try await session.play()
    await session.updateCaptionDisplay(token: token, sequence: 2, geometry: nil, dynamicRange: .hdr)
    inputAssertEqual(await session.hdrCaptionBrightness, .sdrWhite)
    try await gain(becomes: nil)
    try await session.setHDRCaptionBrightness(.scaled(1.5))
    try await gain(becomes: 1.5)
    try await session.setHDRCaptionBrightness(.sdrWhite)
    try await gain(becomes: nil)
    try await session.setHDRCaptionBrightness(.scaled(2))
    try await gain(becomes: 2)
    do {
      try await session.setHDRCaptionBrightness(.scaled(0.5))
      XCTFail("a gain below 1 is refused")
    } catch PlaybackFailure.invalidValue {}
    try await gain(becomes: 2)
    await session.updateCaptionDisplay(token: token, sequence: 3, geometry: nil, dynamicRange: .sdr)
    try await gain(becomes: nil)
    await session.stop()
  }
}
