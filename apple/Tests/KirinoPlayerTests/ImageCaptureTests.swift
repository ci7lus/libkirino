// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import ImageIO
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class ImageCaptureTests: XCTestCase, @unchecked Sendable {
  func testScaledCaptureKeepsOriginalMetadataAndUsesOutputCrop() throws {
    let original = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
    let scaler = try TestVideoScaler(height: 540)
    let sample = try XCTUnwrap(scaler.copy(original))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    let source = PlaybackSourceID(value: 7)
    let identity = PresentationIdentity(
      scope: .init(sourceID: source, generation: 1, epoch: 0),
      nativeEpoch: 0, sampleID: .init(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: .init(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
    for included in [false, true] {
      let caption =
        included
        ? AppliedCaptionSnapshot(
          scope: .init(generation: 1, revision: 1),
          sequence: 77, image: try YUVReference.overlay(), position: nil) : nil
      let copy = try ImageCapture.copy(
        ObservedVideo(
          pixelBuffer: pixel, sample: sample, identity: identity,
          output: .normal, stamp: .init(revision: 1, uptimeNanoseconds: 10)),
        captions: caption, budget: PresentationBudget())
      let captured = try ImageCapture.render(copy, encoding: nil)
      XCTAssertEqual(captured.image.width, 1020)
      XCTAssertEqual(captured.image.height, 518)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.width, 720)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.height, 480)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarNumerator, 4)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarDenominator, 3)
      XCTAssertEqual(captured.metadata.cleanAperture, CGRect(x: 12, y: 4, width: 680, height: 460))
      XCTAssertEqual(captured.captions?.sequence, included ? 77 : nil)
      XCTAssertEqual(captured.metadata.identity, identity)
    }
  }
  func testCaptureOriginBelongsToSampleNotLatestCatalog() throws {
    let scaler = try TestVideoScaler(height: 540)
    let first = try XCTUnwrap(scaler.copy(videoScaleSample(width: 320, height: 180)))
    let next = try XCTUnwrap(scaler.copy(videoScaleSample(width: 320, height: 240)))
    var oldOrigin = KirinoAppleVideoSourceMetadata()
    var newOrigin = KirinoAppleVideoSourceMetadata()
    XCTAssertEqual(kirino_apple_video_source_metadata(first, &oldOrigin), KIRINO_OK)
    XCTAssertEqual(kirino_apple_video_source_metadata(next, &newOrigin), KIRINO_OK)
    XCTAssertEqual(oldOrigin.video.height, 180)
    XCTAssertEqual(newOrigin.video.height, 240)
    scaler.destroy()
    XCTAssertEqual(kirino_apple_video_source_metadata(first, &oldOrigin), KIRINO_OK)
    XCTAssertEqual(oldOrigin.video.height, 180)
  }
  private func source(
    width: Int = 64, height: Int = 48, sar: (Int, Int) = (1, 1),
    budget: PresentationBudget = PresentationBudget(),
    aperture: CGSize? = nil, captions: AppliedCaptionSnapshot? = nil,
    pixelFormat: OSType = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
  ) throws -> DisplayImageSource {
    let sample = try ImageSamples.video(width: width, height: height, pixelFormat: pixelFormat)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, kCVImageBufferPixelAspectRatioKey,
      [
        kCVImageBufferPixelAspectRatioHorizontalSpacingKey: sar.0,
        kCVImageBufferPixelAspectRatioVerticalSpacingKey: sar.1,
      ] as CFDictionary, .shouldPropagate)
    if let aperture {
      CVBufferSetAttachment(
        pixel, kCVImageBufferCleanApertureKey,
        [
          kCVImageBufferCleanApertureWidthKey: aperture.width,
          kCVImageBufferCleanApertureHeightKey: aperture.height,
          kCVImageBufferCleanApertureHorizontalOffsetKey: 0,
          kCVImageBufferCleanApertureVerticalOffsetKey: 0,
        ] as CFDictionary, .shouldPropagate)
    }
    let source = PlaybackSourceID(value: 7)
    let identity = PresentationIdentity(
      scope: PresentationScope(sourceID: source, generation: 1, epoch: 0), nativeEpoch: 0,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: PlaybackTrackID(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
    return try ImageCapture.copy(
      ObservedVideo(
        pixelBuffer: pixel, sample: sample,
        identity: identity, output: .normal,
        stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10)),
      captions: captions, budget: budget)
  }
  func testSARSquarePixelsAndCleanAperture() throws {
    for (sar, expected) in [((8, 9), 640), ((32, 27), 853)] {
      let captured = try ImageCapture.render(
        source(width: 720, height: 480, sar: sar), encoding: nil)
      XCTAssertEqual(captured.metadata.pixelWidth, expected)
      XCTAssertEqual(captured.image.width, expected)
      XCTAssertEqual(captured.image.height, 480)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarNumerator, Int32(sar.0))
    }
  }
  func testInvalidRequestsRejectBeforeRendering() throws {
    for quality in [Double.nan, -.infinity, .infinity, -0.01, 1.01] {
      XCTAssertThrowsError(
        try ImageCaptureRequest(encoding: .jpeg(quality: quality)).validate()
      ) {
        XCTAssertEqual($0 as? ImageCaptureFailure, .invalidRequest)
      }
    }
    XCTAssertThrowsError(
      try ImageOutputLayout.make(width: 8193, height: 1, sarNumerator: 1, sarDenominator: 1))
    XCTAssertThrowsError(
      try ImageOutputLayout.make(
        width: 8192, height: 8192, sarNumerator: 1, sarDenominator: 1))
    XCTAssertThrowsError(
      try ImageOutputLayout.make(width: 720, height: 480, sarNumerator: 1, sarDenominator: 0))
  }
  func testCleanApertureIsCroppedBeforeSARRounding() throws {
    let captured = try ImageCapture.render(
      source(
        width: 720, height: 480, sar: (8, 9),
        aperture: CGSize(width: 704, height: 472)), encoding: .png)
    XCTAssertEqual(captured.metadata.cleanAperture, CGRect(x: 8, y: 4, width: 704, height: 472))
    XCTAssertEqual(captured.image.width, 626)
    XCTAssertEqual(captured.image.height, 472)
  }
  func testUnknownAndContradictoryColorsAreUnavailable() throws {
    let value = try source()
    CVBufferRemoveAttachment(value.pixelBuffer, kCVImageBufferYCbCrMatrixKey)
    XCTAssertThrowsError(try ImageCapture.render(value, encoding: nil)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .unsupportedColorMetadata)
    }
    let other = try source()
    CVBufferSetAttachment(
      other.pixelBuffer, "org.libkirino.video-format" as CFString,
      ["primaries": 1, "matrix": 6, "transfer": 1, "range": 1] as CFDictionary,
      .shouldPropagate)
    XCTAssertThrowsError(try ImageCapture.render(other, encoding: nil)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .unsupportedColorMetadata)
    }
  }
  func testPNGAndJPEGKeepFrozenCaptionCombination() async throws {
    let caption = try await CaptionInformationTests.result()
    let superimpose = try await CaptionInformationTests.result(plane: .superimpose)
    let receipt = AppliedCaptionSnapshot(
      scope: caption.key.scope, sequence: 77,
      results: [caption, superimpose], position: caption.position)
    let empty = try rgba(
      ImageCapture.render(source(width: 720, height: 480), encoding: nil).image)
    for encoding in [ImageEncoding.png, .jpeg(quality: 1)] {
      let value = try source(width: 720, height: 480, captions: receipt)
      let captured = try ImageCapture.render(value, encoding: encoding)
      XCTAssertEqual(captured.captions?.sequence, 77)
      XCTAssertEqual(captured.captions?.caption.text, receipt.caption.text)
      XCTAssertEqual(captured.captions?.superimpose.text, receipt.superimpose.text)
      XCTAssertNotEqual(try rgba(captured.image), empty)
      XCTAssertNotNil(captured.encodedData)
    }
  }
  func testDisplayRasterExportsThroughItsCodedVideoRect() throws {
    let space = CGColorSpaceCreateDeviceRGB()
    let context = try XCTUnwrap(
      CGContext(
        data: nil, width: 16, height: 12, bitsPerComponent: 8, bytesPerRow: 64,
        space: space,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    context.setFillColor(CGColor(red: 1, green: 0, blue: 0, alpha: 1))
    context.fill(CGRect(x: 0, y: 0, width: 16, height: 12))
    let red = try XCTUnwrap(context.makeImage())
    let image = CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 128, height: 128),
      regions: [.init(rect: CGRect(x: 32, y: 40, width: 32, height: 24), image: red)])
    let geometry = ResolvedCaptionGeometry(
      target: CaptionTarget(
        pixelWidth: 128, pixelHeight: 128,
        videoRect: CGRect(x: 0, y: 16, width: 128, height: 96)),
      presentation: .init(viewportCanvas: true))
    let receipt = AppliedCaptionSnapshot(
      scope: CaptionScope(generation: 1, revision: 1), sequence: 1, image: image,
      position: nil,
      geometry: geometry)
    let actual = try ImageCapture.render(source(captions: receipt), encoding: nil).image
    let bytes = try rgba(actual)
    let offset = (14 * 64 + 18) * 4
    XCTAssertGreaterThan(bytes[offset], 240)
    XCTAssertLessThan(bytes[offset + 1], 60)
    let above = (5 * 64 + 18) * 4
    XCTAssertLessThan(bytes[above], 200)
  }
  func testRetainedResultsLimitAndReleaseRecovery() throws {
    let budget = PresentationBudget(maxOwners: 4, maxBytes: 16 << 20)
    var held: [CapturedImage] = []
    for _ in 0..<4 {
      held.append(try ImageCapture.render(source(budget: budget), encoding: .png))
    }
    XCTAssertEqual(budget.usage.owners, 4)
    XCTAssertThrowsError(try source(budget: budget)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .busy)
    }
    held.removeAll()
    XCTAssertEqual(budget.usage.owners, 0)
    XCTAssertEqual(budget.usage.bytes, 0)
    _ = try ImageCapture.render(source(budget: budget), encoding: .png)
  }
  func testPNGAndJPEGPreserveOwnedRasterAndSRGB() throws {
    for encoding in [ImageEncoding.png, .jpeg(quality: 1)] {
      let captured = try ImageCapture.render(source(), encoding: encoding)
      let data = try XCTUnwrap(captured.encodedData)
      let decoded = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
      let image = try XCTUnwrap(CGImageSourceCreateImageAtIndex(decoded, 0, nil))
      XCTAssertEqual(image.width, captured.image.width)
      XCTAssertEqual(image.height, captured.image.height)
      XCTAssertEqual(captured.metadata.outputColorSpace, "sRGB")
      let original = try rgba(captured.image)
      let roundTrip = try rgba(image)
      if encoding == .png {
        XCTAssertEqual(original, roundTrip)
      } else {
        for offset in stride(
          from: 8 * image.width * 4 + 8 * 4,
          to: (image.height - 8) * image.width * 4, by: 4)
        {
          for channel in 0..<3 {
            XCTAssertLessThanOrEqual(
              abs(Int(original[offset + channel]) - Int(roundTrip[offset + channel])),
              12)
          }
        }
      }
    }
  }
  func testDetachedCGImageAndDataKeepReservation() throws {
    let budget = PresentationBudget(maxOwners: 1, maxBytes: 1 << 20)
    var image: CGImage?
    var data: Data?
    try autoreleasepool {
      let captured = try ImageCapture.render(source(budget: budget), encoding: .png)
      image = captured.image
      data = captured.encodedData
    }
    XCTAssertEqual(budget.usage.owners, 1)
    image = nil
    XCTAssertEqual(budget.usage.owners, 1)
    XCTAssertGreaterThan(try XCTUnwrap(data).count, 0)
    data = nil
    XCTAssertEqual(budget.usage.owners, 0)
    XCTAssertEqual(budget.usage.bytes, 0)
  }
  func testTwoJobsThenBusyWithoutQueue() throws {
    let budget = PresentationBudget()
    var a: ImageJobReservation? = try budget.reserveJob()
    var b: ImageJobReservation? = try budget.reserveJob()
    XCTAssertEqual(budget.usage.jobs, 2)
    XCTAssertThrowsError(try budget.reserveJob()) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .busy)
    }
    a = nil
    b = nil
    XCTAssertEqual(budget.usage.jobs, 0)
    withExtendedLifetime((a, b)) {}
  }
  func testFiniteEncoderRejectsWriteBeyondReservation() throws {
    let value = try source()
    let captured = try ImageCapture.render(value, encoding: nil)
    XCTAssertThrowsError(
      try ImageEncoder.encode(
        captured.image, encoding: .png,
        capacity: 1, lease: value.lease)
    ) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .limit)
    }
  }
  func testCancelledImageJobDoesNotDeliver() async throws {
    let value = try source()
    let task = Task { () throws -> CapturedImage in
      withUnsafeCurrentTask { $0?.cancel() }
      return try ImageCapture.render(value, encoding: .png)
    }
    do {
      _ = try await task.value
      XCTFail("Cancelled image job delivered a result")
    } catch {
      XCTAssertEqual(error as? ImageCaptureFailure, .cancelled)
    }
  }
  func testImageTopAndBottomKeepVideoOrientation() throws {
    let value = try source()
    let pixel = value.pixelBuffer
    CVPixelBufferLockBaseAddress(pixel, [])
    let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
    let rowBytes = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0)
    for y in 0..<48 { memset(base.advanced(by: y * rowBytes), y < 24 ? 180 : 40, rowBytes) }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    let image = try ImageCapture.render(value, encoding: .png).image
    let bytes = try XCTUnwrap(image.dataProvider?.data) as Data
    XCTAssertGreaterThan(
      Int(bytes[8 * image.bytesPerRow + 8 * 4]),
      Int(bytes[40 * image.bytesPerRow + 8 * 4]) + 100)
  }
  func test601And709VideoAndFullRangeColorPatches() throws {
    for (matrix, full, y, u, v) in [
      (6, false, 81, 90, 240), (6, true, 76, 85, 255),
      (1, false, 63, 102, 240), (1, true, 54, 99, 255),
    ] {
      let value = try source(
        pixelFormat: full
          ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
      let pixel = value.pixelBuffer
      CVBufferSetAttachment(
        pixel, kCVImageBufferYCbCrMatrixKey,
        matrix == 6
          ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
        .shouldPropagate)
      CVPixelBufferLockBaseAddress(pixel, [])
      let luma = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
      memset(luma, Int32(y), CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) * 48)
      let chroma = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 1))
        .assumingMemoryBound(to: UInt8.self)
      for offset in stride(
        from: 0, to: CVPixelBufferGetBytesPerRowOfPlane(pixel, 1) * 24, by: 2)
      {
        chroma[offset] = UInt8(u)
        chroma[offset + 1] = UInt8(v)
      }
      CVPixelBufferUnlockBaseAddress(pixel, [])
      let captured = try ImageCapture.render(value, encoding: .jpeg(quality: 1))
      let bytes = try XCTUnwrap(captured.image.dataProvider?.data) as Data
      let offset = 8 * captured.image.bytesPerRow + 8 * 4
      XCTAssertGreaterThanOrEqual(bytes[offset], 243)
      XCTAssertLessThanOrEqual(bytes[offset + 1], 12)
      XCTAssertLessThanOrEqual(bytes[offset + 2], 12)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.matrixCoefficients, UInt16(matrix))
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.colorRange, full ? 2 : 1)
    }
  }
  private func rgba(_ image: CGImage) throws -> Data {
    var data = Data(count: image.width * image.height * 4)
    try data.withUnsafeMutableBytes { bytes in
      let context = try XCTUnwrap(
        CGContext(
          data: bytes.baseAddress, width: image.width,
          height: image.height, bitsPerComponent: 8, bytesPerRow: image.width * 4,
          space: CGColorSpace(name: CGColorSpace.sRGB)!,
          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
      context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
    }
    return data
  }
}
