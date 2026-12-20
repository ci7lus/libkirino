// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import KirinoAppleBridge
import Metal
import XCTest

@testable import KirinoPlayer

final class YUVCaptionCompositorTests: XCTestCase, @unchecked Sendable {
  func testProfileCBurnInReadsNativePixelsAndWritesLargerDestination() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-oneseg")
    let track = try XCTUnwrap(catalog.tracks.first { $0.kind == .caption })
    let document = try XCTUnwrap(
      timeline.select(
        component: track.id, plane: .caption,
        at: PlaybackTime(value: 1500, timescale: 1000), settings: .init(), revision: 1))
    var request = KirinoCaptionRenderRequest()
    request.width = 960
    request.height = 540
    let image = try await document.render(request: request, fonts: .init())
    let sample = try videoScaleSample()
    let compositor = try await YUVCaptionCompositor.make()
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(image),
      target: .init(pixelWidth: request.width, pixelHeight: request.height))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
    XCTAssertEqual(CVPixelBufferGetWidth(pixel), 960)
    XCTAssertEqual(CVPixelBufferGetHeight(pixel), 540)
    XCTAssertEqual(image.size, CGSize(width: 960, height: 540))
    let plain = try await compositor.compose(
      sample: sample, identity: identity,
      captions: captions(nil), target: .init(pixelWidth: request.width, pixelHeight: request.height)
    )
    XCTAssertNotEqual(
      try YUVReference.codes(result.sample, plane: 0, depth: 8),
      try YUVReference.codes(plain.sample, plane: 0, depth: 8))
    XCTAssertEqual(result.textures.first { $0.purpose == "sourceY" }?.width, 320)
    XCTAssertEqual(result.textures.first { $0.purpose == "destinationY" }?.width, 960)
    XCTAssertEqual(result.textures.first { $0.purpose == "captionRGBA" }?.height, 540)
    XCTAssertEqual(plain.textures.first { $0.purpose == "captionRGBA" }?.width, 1)
    XCTAssertEqual(CMSampleBufferGetImageBuffer(sample).map(CVPixelBufferGetHeight), 180)
    XCTAssertEqual(result.identity, identity)
  }
  func testScaledPiPPreservesOffsetApertureAndUsesCenteredChroma() async throws {
    let sample = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    let compositor = try await YUVCaptionCompositor.make()
    let scaled = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(nil),
      target: .init(pixelWidth: 1440, pixelHeight: 720))
    let description = try XCTUnwrap(CMSampleBufferGetFormatDescription(scaled.sample))
    XCTAssertEqual(
      CMVideoFormatDescriptionGetCleanAperture(description, originIsAtTopLeft: true),
      CGRect(x: 24, y: 6, width: 1360, height: 690))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(scaled.sample))
    let (_, numerator, denominator) = try ImageVideoMetadata.read(pixel)
    XCTAssertEqual(numerator, denominator)
    for key in [
      kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocationBottomFieldKey,
    ] {
      XCTAssertEqual(
        CVBufferCopyAttachment(pixel, key, nil) as? String,
        kCVImageBufferChromaLocation_Center as String)
    }
    let original = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    XCTAssertEqual(
      CVBufferCopyAttachment(original, kCVImageBufferChromaLocationTopFieldKey, nil) as? String,
      kCVImageBufferChromaLocation_Left as String)
  }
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
      scope: CaptionScope(generation: 1, revision: 1), sequence: 1,
      image: image, position: .invalid)
  }
  func testProfileCRasterChangesYUVPixels() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-oneseg")
    let track = try XCTUnwrap(catalog.tracks.first { $0.kind == .caption })
    let document = try XCTUnwrap(
      timeline.select(
        component: track.id, plane: .caption,
        at: PlaybackTime(value: 1500, timescale: 1000), settings: .init(), revision: 1))
    var request = KirinoCaptionRenderRequest()
    request.width = 320
    request.height = 180
    let image = try await document.render(request: request, fonts: .init())
    let sample = try ImageSamples.video(
      width: 320, height: 180,
      pixelFormat: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, kCVImageBufferYCbCrMatrixKey,
      kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
    CVBufferSetAttachment(
      pixel, kCVImageBufferChromaLocationTopFieldKey,
      kCVImageBufferChromaLocation_Left, .shouldPropagate)
    CVPixelBufferLockBaseAddress(pixel, [])
    for plane in 0..<2 {
      memset(
        CVPixelBufferGetBaseAddressOfPlane(pixel, plane), plane == 0 ? 100 : 128,
        CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
          * CVPixelBufferGetHeightOfPlane(pixel, plane))
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    let compositor = try await YUVCaptionCompositor.make()
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(image))
    let codes = try YUVReference.codes(result.sample, plane: 0, depth: 8)
    XCTAssertTrue(codes.contains { $0 != 100 })
    XCTAssertNotNil(result.gpuSeconds)
  }
  func testLeftAndCenterChromaUseTheirOwnHorizontalPhaseAtSharpEdges() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    for depth in [8, 10] {
      for column in [0, 1, 3, 7] {
        let bytes = Data(
          (0..<48).flatMap { index -> [UInt8] in
            let alpha: UInt8 = index % 8 == column ? 255 : 0
            return [alpha, 0, 0, alpha]
          })
        let provider = CGDataProvider(data: bytes as CFData)!
        let image = CGImage(
          width: 8, height: 6, bitsPerComponent: 8, bitsPerPixel: 32,
          bytesPerRow: 32, space: CGColorSpace(name: CGColorSpace.sRGB)!,
          bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
          provider: provider, decode: nil, shouldInterpolate: false,
          intent: .defaultIntent)!
        let overlay = CaptionImage(
          start: .invalid, end: .invalid, size: CGSize(width: 8, height: 6),
          regions: [.init(rect: CGRect(x: 0, y: 0, width: 8, height: 6), image: image)])
        for left in [true, false] {
          let sample = try YUVReference.sample(depth: depth, full: false, matrix: 1)
          let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
          CVBufferSetAttachment(
            pixel, kCVImageBufferChromaLocationTopFieldKey,
            left
              ? kCVImageBufferChromaLocation_Left
              : kCVImageBufferChromaLocation_Center, .shouldPropagate)
          let result = try await compositor.compose(
            sample: sample, identity: identity, captions: captions(overlay))
          let codes = try YUVReference.codes(result.sample, plane: 1, depth: depth)
          let scale = depth == 10 ? 4.0 : 1.0
          for cell in 0..<4 {
            // Left: symmetric triangle at x=2*cell. Center: box at x=2*cell+0.5.
            let taps: [(Int, Double)] =
              left ? [(-1, 0.25), (0, 0.5), (1, 0.25)] : [(0, 0.5), (1, 0.5)]
            let alpha = taps.reduce(0.0) { sum, tap in
              sum + (min(7, max(0, cell * 2 + tap.0)) == column ? tap.1 : 0)
            }
            for channel in 0..<2 {
              let coefficient = channel == 0 ? -0.2126 / (2 * (1 - 0.0722)) : 0.5
              let expected = Int(
                (128 * scale + coefficient * 224 * scale * alpha).rounded())
              XCTAssertLessThanOrEqual(
                abs(codes[cell * 2 + channel] - expected), 1,
                "depth=\(depth) left=\(left) column=\(column) cell=\(cell)")
            }
          }
        }
      }
    }
  }

  /// A 10-bit video-range HLG frame with BT.2020 coding, as BS4K and BS8K decode.
  private func hlgSample(
    width: Int, height: Int,
    transfer: CFString = kCVImageBufferTransferFunction_ITU_R_2100_HLG,
    full: Bool = false
  ) throws -> CMSampleBuffer {
    let sample = try ImageSamples.video(
      width: width, height: height,
      pixelFormat: full
        ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
        : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    for (key, value) in [
      (kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020),
      (kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020),
      (kCVImageBufferTransferFunctionKey, transfer),
      (kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_TopLeft),
    ] {
      CVBufferSetAttachment(pixel, key, value, .shouldPropagate)
    }
    CVPixelBufferLockBaseAddress(pixel, [])
    for plane in 0..<2 {
      let words = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
        .assumingMemoryBound(to: UInt16.self)
      let count =
        CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
        * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2
      for i in 0..<count { words[i] = UInt16(plane == 0 ? 400 : 512) << 6 }
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    return try YUVCaptionCompositor.share(sample, pixel: pixel)
  }
  private func opaque(
    red: UInt8, green: UInt8, blue: UInt8, canvas: CGSize, rect: CGRect
  ) throws -> CaptionImage {
    let width = Int(rect.width)
    let height = Int(rect.height)
    let bytes = Data((0..<(width * height)).flatMap { _ in [red, green, blue, 255] })
    let image = try XCTUnwrap(
      CGImage(
        width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
        bytesPerRow: width * 4, space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: XCTUnwrap(CGDataProvider(data: bytes as CFData)), decode: nil,
        shouldInterpolate: false, intent: .defaultIntent))
    return CaptionImage(
      start: .invalid, end: .invalid, size: canvas, regions: [.init(rect: rect, image: image)])
  }

  func testHLGCaptionWhiteIsReferenceWhite() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try hlgSample(width: 8, height: 6)
    let size = CGSize(width: 8, height: 6)
    let result = try await compositor.compose(
      sample: sample, identity: identity,
      captions: captions(
        opaque(
          red: 255, green: 255, blue: 255, canvas: size, rect: CGRect(origin: .zero, size: size))))
    // BT.2408: reference white is the 75% HLG signal, 64 + 0.75 · 876 in 10-bit video range.
    XCTAssertTrue(
      try YUVReference.codes(result.sample, plane: 0, depth: 10).allSatisfy { abs($0 - 721) <= 1 })
    XCTAssertTrue(
      try YUVReference.codes(result.sample, plane: 1, depth: 10).allSatisfy { abs($0 - 512) <= 1 })
  }

  func testPQCaptionWhiteIs203NitsInBothRanges() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let transfer = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
    for (full, white) in [(false, 573), (true, 594)] {
      let sample = try hlgSample(width: 8, height: 6, transfer: transfer, full: full)
      let result = try await compositor.compose(
        sample: sample, identity: identity,
        captions: captions(
          opaque(
            red: 255, green: 255, blue: 255, canvas: CGSize(width: 8, height: 6),
            rect: CGRect(x: 0, y: 0, width: 8, height: 2))))
      let luma = try YUVReference.codes(result.sample, plane: 0, depth: 10)
      XCTAssertTrue(luma.prefix(16).allSatisfy { abs($0 - white) <= 1 })
      XCTAssertTrue(luma.dropFirst(16).allSatisfy { $0 == 400 })
      XCTAssertTrue(
        try YUVReference.codes(result.sample, plane: 1, depth: 10).allSatisfy { $0 == 512 })
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
      XCTAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
        transfer as String)
    }
  }

  func testHLGCaptionColorUsesBT2020AndTopLeftChromaRows() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    // BT.709 red in BT.2020 at reference white, through the BT.2100 inverse OOTF and OETF.
    func oetf(_ e: Double) -> Double {
      e <= 1 / 12 ? (3 * e).squareRoot() : 0.17883277 * log(12 * e - 0.28466892) + 0.55991073
    }
    let display = [0.6274, 0.0691, 0.0164].map { $0 * 0.203 }
    let yd = 0.2627 * display[0] + 0.6780 * display[1] + 0.0593 * display[2]
    let signal = display.map { oetf($0 * pow(yd, -1.0 / 6)) }
    let luma = 0.2627 * signal[0] + 0.6780 * signal[1] + 0.0593 * signal[2]
    let cb = (signal[2] - luma) / (2 * (1 - 0.0593))
    let cr = (signal[0] - luma) / (2 * (1 - 0.2627))
    for row in 0..<6 {
      let sample = try hlgSample(width: 8, height: 6)
      let result = try await compositor.compose(
        sample: sample, identity: identity,
        captions: captions(
          opaque(
            red: 255, green: 0, blue: 0, canvas: CGSize(width: 8, height: 6),
            rect: CGRect(x: 0, y: row, width: 8, height: 1))))
      let lumaCodes = try YUVReference.codes(result.sample, plane: 0, depth: 10)
      for y in 0..<6 {
        let expected = y == row ? Int((64 + luma * 876).rounded()) : 400
        XCTAssertLessThanOrEqual(abs(lumaCodes[y * 8] - expected), 1, "row=\(row) y=\(y)")
      }
      let chromaCodes = try YUVReference.codes(result.sample, plane: 1, depth: 10)
      for line in 0..<3 {
        // Top-left siting puts chroma line j on luma row 2j: [1 2 1] / 4 over rows 2j−1…2j+1.
        let alpha = [(-1, 0.25), (0, 0.5), (1, 0.25)].reduce(0.0) { sum, tap in
          sum + (min(5, max(0, line * 2 + tap.0)) == row ? tap.1 : 0)
        }
        for (channel, value) in [cb, cr].enumerated() {
          let expected = Int((512 + value * 896 * alpha).rounded())
          XCTAssertLessThanOrEqual(
            abs(chromaCodes[line * 8 + channel] - expected), 1,
            "row=\(row) line=\(line) channel=\(channel)")
        }
      }
    }
  }

  func testFrameAboveFourKIsRefused() async throws {
    let compositor = try await YUVCaptionCompositor.make(outputLimit: 256 * 1024 * 1024)
    let sample = try hlgSample(width: 7680, height: 4320)
    do {
      _ = try await compositor.compose(sample: sample, identity: identity, captions: captions(nil))
      XCTFail("8K frame was composed")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .unsupportedPixelFormat) }
    XCTAssertEqual(compositor.outputUsage.peakBytes, 0)
  }

  func testCaptionlessYUVDoesNotRequireColorConversionMetadata() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferRemoveAttachment(pixel, kCVImageBufferYCbCrMatrixKey)
    let empty = AppliedCaptionSnapshot(
      scope: CaptionScope(generation: 1, revision: 0),
      sequence: 0, image: nil, position: nil, output: .pictureInPicture)
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: empty)
    XCTAssertNil(result.gpuSeconds)
    CVBufferSetAttachment(
      pixel, kCVImageBufferYCbCrMatrixKey, "Unknown" as CFString, .shouldPropagate)
    let scaled = try await compositor.compose(
      sample: sample, identity: identity, captions: empty,
      target: .init(pixelWidth: 16, pixelHeight: 12))
    XCTAssertEqual(scaled.textures.last?.width, 1)
    for plane in 0..<2 {
      XCTAssertEqual(
        try YUVReference.codes(result.sample, plane: plane, depth: 8),
        try YUVReference.codes(sample, plane: plane, depth: 8))
    }
  }

  func testNV12And10BitMatrixRangeAlphaAndChromaEdges() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    for depth in [8, 10] {
      for full in [false, true] {
        for matrix in [1, 6] {
          let sample = try YUVReference.sample(depth: depth, full: full, matrix: matrix)
          let result = try await compositor.compose(
            sample: sample, identity: identity,
            captions: captions(YUVReference.overlay()))
          for plane in 0..<2 {
            let actual = try YUVReference.codes(
              result.sample, plane: plane, depth: depth)
            let expected = YUVReference.expected(
              depth: depth, full: full, matrix: matrix, plane: plane)
            XCTAssertEqual(actual.count, expected.count)
            XCTAssertLessThanOrEqual(
              zip(actual, expected).map { abs($0 - $1) }.max() ?? Int.max, 1,
              "depth=\(depth), full=\(full), matrix=\(matrix), plane=\(plane)")
          }
          XCTAssertEqual(
            try YUVReference.codes(sample, plane: 0, depth: depth),
            Array(repeating: depth == 10 ? 400 : 100, count: 48))
        }
      }
    }
  }
  func testNoCaptionReturnsUnmodifiedYUVAndScheduledTiming() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let originalPixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      originalPixel, kCVImageBufferPixelAspectRatioKey,
      [
        kCVImageBufferPixelAspectRatioHorizontalSpacingKey: 4,
        kCVImageBufferPixelAspectRatioVerticalSpacingKey: 3,
      ] as CFDictionary, .shouldPropagate)
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(nil))
    let outputPixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
    XCTAssertEqual(result.identity, identity)
    XCTAssertEqual(
      CVPixelBufferGetPixelFormatType(outputPixel),
      CVPixelBufferGetPixelFormatType(originalPixel))
    XCTAssertEqual(
      CVBufferCopyAttachment(outputPixel, kCVImageBufferPixelAspectRatioKey, nil)
        as? [String: Int],
      CVBufferCopyAttachment(originalPixel, kCVImageBufferPixelAspectRatioKey, nil)
        as? [String: Int])
    XCTAssertEqual(
      CMSampleBufferGetPresentationTimeStamp(result.sample),
      CMSampleBufferGetPresentationTimeStamp(sample))
    XCTAssertEqual(CMSampleBufferGetDuration(result.sample), CMSampleBufferGetDuration(sample))
    XCTAssertEqual(
      try YUVReference.codes(result.sample, plane: 0, depth: 8),
      try YUVReference.codes(sample, plane: 0, depth: 8))
    let attachments =
      CMSampleBufferGetSampleAttachmentsArray(result.sample, createIfNecessary: false)
      as? [[String: Any]]
    XCTAssertNil(attachments?.first?[kCMSampleAttachmentKey_DisplayImmediately as String])
  }
  func testUnsupportedMatrixNeverFallsBackToRGB() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    setVideoFormat(pixel, primaries: 1, transfer: 1, matrix: 8)
    do {
      _ = try await compositor.compose(
        sample: sample, identity: identity, captions: captions(YUVReference.overlay()))
      XCTFail("Unsupported matrix was accepted")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .unsupportedColorMetadata) }
  }
  func testVideoDeclaringNoColorComposesCaptionsAsBT709() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    removeColor(pixel)
    setVideoFormat(pixel, primaries: -1, transfer: -1, matrix: -1)
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(YUVReference.overlay()))
    for plane in 0..<2 {
      let actual = try YUVReference.codes(result.sample, plane: plane, depth: 8)
      let expected = YUVReference.expected(depth: 8, full: false, matrix: 1, plane: plane)
      XCTAssertEqual(actual.count, expected.count)
      XCTAssertLessThanOrEqual(
        zip(actual, expected).map { abs($0 - $1) }.max() ?? Int.max, 1, "plane=\(plane)")
    }
    XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil))
  }
  func testPartlyDeclaredColorComposesCaptions() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferRemoveAttachment(pixel, kCVImageBufferYCbCrMatrixKey)
    setVideoFormat(pixel, primaries: -1, transfer: -1, matrix: -1)
    let result = try await compositor.compose(
      sample: sample, identity: identity, captions: captions(YUVReference.overlay()))
    let actual = try YUVReference.codes(result.sample, plane: 0, depth: 8)
    let expected = YUVReference.expected(depth: 8, full: false, matrix: 1, plane: 0)
    XCTAssertEqual(actual.count, expected.count)
    XCTAssertLessThanOrEqual(zip(actual, expected).map { abs($0 - $1) }.max() ?? Int.max, 1)
  }
  private func removeColor(_ pixel: CVPixelBuffer) {
    for key in [
      kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
      kCVImageBufferYCbCrMatrixKey,
    ] { CVBufferRemoveAttachment(pixel, key) }
  }
  private func setVideoFormat(_ pixel: CVPixelBuffer, primaries: Int, transfer: Int, matrix: Int) {
    CVBufferSetAttachment(
      pixel, "org.libkirino.video-format" as CFString,
      ["primaries": primaries, "transfer": transfer, "matrix": matrix, "range": 1] as CFDictionary,
      .shouldPropagate)
  }
  func testOffscreenRegionsClipAndKeepTenBitShiftCoding() async throws {
    let compositor = try await YUVCaptionCompositor.make()
    let sample = try YUVReference.sample(depth: 10, full: false, matrix: 1)
    let result = try await compositor.compose(
      sample: sample, identity: identity,
      captions: captions(YUVReference.overlay(offset: CGPoint(x: -2, y: -1))))
    for plane in 0..<2 {
      let actual = try YUVReference.codes(result.sample, plane: plane, depth: 10)
      let expected = YUVReference.expected(
        depth: 10, full: false, matrix: 1, plane: plane, offset: (-2, -1))
      XCTAssertLessThanOrEqual(zip(actual, expected).map { abs($0 - $1) }.max() ?? Int.max, 1)
    }
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
    CVPixelBufferLockBaseAddress(pixel, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
    for plane in 0..<2 {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
        .assumingMemoryBound(to: UInt16.self)
      let count =
        CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
        * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2
      XCTAssertTrue((0..<count).allSatisfy { base[$0] & 63 == 0 })
    }
    XCTAssertEqual(result.textures.count, 5)
    XCTAssertTrue(
      result.textures.filter { $0.purpose != "captionRGBA" }.allSatisfy {
        $0.pixelFormat == MTLPixelFormat.r16Unorm.rawValue
          || $0.pixelFormat == MTLPixelFormat.rg16Unorm.rawValue
      })
  }
  private func until(_ condition: @Sendable () -> Bool) async throws {
    let deadline = ContinuousClock.now + .seconds(2)
    while !condition() && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(1))
    }
    XCTAssertTrue(condition())
  }
  func testGPUCancellationRetainsReservationsUntilActualCompletion() async throws {
    let gate = try YUVGPUEventGate()
    defer { gate.open() }
    let compositor = try await YUVCaptionCompositor.make(beforeEncode: { gate.hold($0) })
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let identity = identity
    let caption = try captions(YUVReference.overlay())
    let task = Task {
      try await compositor.compose(sample: sample, identity: identity, captions: caption)
    }
    try await until { gate.count == 1 }
    task.cancel()
    XCTAssertEqual(compositor.gpuUsage.owners, 1)
    XCTAssertGreaterThan(compositor.gpuUsage.bytes, 0)
    XCTAssertEqual(compositor.outputUsage.owners, 1)
    gate.open()
    do {
      _ = try await task.value
      XCTFail("Cancelled GPU result delivered")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .cancelled) }
    try await until { compositor.gpuUsage.bytes == 0 && compositor.outputUsage.bytes == 0 }
  }
  func testTwoInflightAndByteLimits() async throws {
    let gate = try YUVGPUEventGate()
    defer { gate.open() }
    let compositor = try await YUVCaptionCompositor.make(beforeEncode: { gate.hold($0) })
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    let identity = identity
    let caption = try captions(YUVReference.overlay())
    let shared = FrozenCoverFrame(sample: sample)
    let a = Task {
      try await compositor.compose(
        sample: shared.sample, identity: identity, captions: caption)
    }
    let b = Task {
      try await compositor.compose(
        sample: shared.sample, identity: identity, captions: caption)
    }
    try await until { gate.count == 2 }
    do {
      _ = try await compositor.compose(sample: sample, identity: identity, captions: caption)
      XCTFail("Third GPU job exceeded admission")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .resourceLimit) }
    XCTAssertEqual(compositor.gpuUsage.owners, 2)
    gate.open()
    _ = try await a.value
    _ = try await b.value
    try await until { compositor.gpuUsage.bytes == 0 }
    XCTAssertGreaterThan(compositor.gpuUsage.peakBytes, 0)
    let tiny = try await YUVCaptionCompositor.make(gpuLimit: 1)
    do {
      _ = try await tiny.compose(sample: sample, identity: identity, captions: caption)
      XCTFail("GPU allocation exceeded byte reservation")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .resourceLimit) }
    XCTAssertEqual(tiny.gpuUsage.bytes, 0)
    XCTAssertEqual(tiny.outputUsage.bytes, 0)
  }
  func testInjectedGPUFailureReleasesResourcesWithoutPublishingSample() async throws {
    let compositor = try await YUVCaptionCompositor.make(afterGPU: {
      throw YUVCompositionFailure.gpuFailure
    })
    let sample = try YUVReference.sample(depth: 8, full: false, matrix: 1)
    do {
      _ = try await compositor.compose(
        sample: sample, identity: identity, captions: captions(YUVReference.overlay()))
      XCTFail("Failed GPU job published a sample")
    } catch { XCTAssertEqual(error as? YUVCompositionFailure, .gpuFailure) }
    try await until { compositor.gpuUsage.bytes == 0 && compositor.outputUsage.bytes == 0 }
  }
}

private final class YUVGPUEventGate: @unchecked Sendable {
  private let event: any MTLSharedEvent
  private let lock = NSLock()
  private var submitted = 0
  var count: Int { lock.withLock { submitted } }
  init() throws {
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    event = try XCTUnwrap(device.makeSharedEvent())
  }
  func hold(_ command: any MTLCommandBuffer) {
    command.encodeWaitForEvent(event, value: 1)
    lock.withLock { submitted += 1 }
  }
  func open() { event.signaledValue = 1 }
}
