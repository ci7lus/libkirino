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
    let sample = try videoScaleSample(
      width: 720, height: 480, sar: (4, 3),
      aperture: CGRect(x: 12, y: 4, width: 680, height: 460))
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
      let captured = try ImageCapture.render(copy, request: .init(minimumOutputHeight: 540))
      XCTAssertEqual(captured.image.width, 1064)
      XCTAssertEqual(captured.image.height, 540)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.width, 720)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.height, 480)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarNumerator, 4)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarDenominator, 3)
      XCTAssertEqual(captured.metadata.cleanAperture, CGRect(x: 12, y: 4, width: 680, height: 460))
      XCTAssertEqual(captured.captions?.sequence, included ? 77 : nil)
      XCTAssertEqual(captured.metadata.identity, identity)
    }
  }
  func testEnlargedProfileCCaptionsMatchDirectFullSizeRendering() async throws {
    let coordinator = CaptionCoordinator(apply: { _ in })
    let request = ImageCaptureRequest(minimumOutputHeight: 1080)
    func receipt(height: Int32) async throws -> AppliedCaptionSnapshot {
      let width = height * 16 / 9
      let result = try await CaptionInformationTests.result(
        width: width, height: height, at: .init(value: 1500, timescale: 1000), fixture: "p5-oneseg")
      return AppliedCaptionSnapshot(
        scope: result.key.scope, sequence: 77, results: [result], position: result.position,
        geometry: .init(
          target: .init(pixelWidth: width, pixelHeight: height), presentation: .init()))
    }
    // The same solid YUV picture lets us compare every pixel against a native 1080p raster.
    let full = try await source(width: 1920, height: 1080, captions: receipt(height: 1080))
    let expected = try rgba(ImageCapture.render(full, request: .init()).image)
    for height: Int32 in [180, 720] {
      let applied = try await receipt(height: height)
      let small = try source(width: 320, height: 180, captions: applied)
      let raster = try await ImageCapture.redrawCaptions(
        for: small, request: request, coordinator: coordinator)
      let image = try ImageCapture.render(small, request: request, captionRaster: raster)
      XCTAssertEqual(image.captions?.image?.size.height, CGFloat(height))
      XCTAssertTrue(try rgba(image.image) == expected)
      let stretched = try ImageCapture.render(
        source(width: 320, height: 180, captions: applied), request: request)
      XCTAssertFalse(try rgba(stretched.image) == expected)
    }
  }
  func testOutputHeightIsOptionalValidatedAndNeverReducesTheImage() throws {
    XCTAssertNil(ImageCaptureRequest().minimumOutputHeight)
    for n in [0, -1, 2161, Int.max] {
      XCTAssertThrowsError(try ImageCaptureRequest(minimumOutputHeight: n).validate()) {
        XCTAssertEqual($0 as? ImageCaptureFailure, .invalidRequest)
      }
    }
    for n in [1, 720, 2160] {
      XCTAssertNoThrow(try ImageCaptureRequest(minimumOutputHeight: n).validate())
    }
    for (width, height, sar, minimum, expectedWidth, expectedHeight) in [
      (320, 180, (1, 1), 720, 1280, 720), (320, 240, (1, 1), 720, 960, 720),
      (720, 480, (32, 27), 720, 1280, 720), (1440, 1080, (4, 3), 720, 1920, 1080),
      (320, 180, (1, 1), 361, 642, 361),
    ] {
      let image = try ImageCapture.render(
        source(width: width, height: height, sar: sar),
        request: .init(includeCaptions: false, minimumOutputHeight: minimum))
      XCTAssertEqual(image.metadata.pixelWidth, expectedWidth)
      XCTAssertEqual(image.metadata.pixelHeight, expectedHeight)
      XCTAssertEqual(image.metadata.sourceVideoMetadata.height, Int32(height))
    }
    XCTAssertThrowsError(
      try ImageCapture.render(
        source(width: 320, height: 20),
        request: .init(minimumOutputHeight: 720))
    ) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .limit)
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
        source(width: 720, height: 480, sar: sar), request: .init())
      XCTAssertEqual(captured.metadata.pixelWidth, expected)
      XCTAssertEqual(captured.image.width, expected)
      XCTAssertEqual(captured.image.height, 480)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.sarNumerator, Int32(sar.0))
    }
  }
  func testInvalidRequestsRejectBeforeRendering() throws {
    for quality in [Double.nan, -.infinity, .infinity, -0.01, 1.01] {
      XCTAssertThrowsError(
        try ImageCaptureRequest(sdrVideo: .jpeg(quality: quality)).validate()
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
      try ImageOutputLayout.make(
        width: 8192, height: 4321, sarNumerator: 1, sarDenominator: 1))
    XCTAssertNoThrow(
      try ImageOutputLayout.make(
        width: 8192, height: 4320, sarNumerator: 1, sarDenominator: 1))
    XCTAssertThrowsError(
      try ImageOutputLayout.make(width: 720, height: 480, sarNumerator: 1, sarDenominator: 0))
  }
  func testCleanApertureIsCroppedBeforeSARRounding() throws {
    let captured = try ImageCapture.render(
      source(
        width: 720, height: 480, sar: (8, 9),
        aperture: CGSize(width: 704, height: 472)), request: .init(sdrVideo: .png))
    XCTAssertEqual(captured.metadata.cleanAperture, CGRect(x: 8, y: 4, width: 704, height: 472))
    XCTAssertEqual(captured.image.width, 626)
    XCTAssertEqual(captured.image.height, 472)
  }
  func testMissingColorAndConflictingRangeStillProduceImages() throws {
    let value = try source()
    CVBufferRemoveAttachment(value.pixelBuffer, kCVImageBufferYCbCrMatrixKey)
    XCTAssertEqual(try ImageCapture.render(value, request: .init()).metadata.outputColor, .sRGB)
    let other = try source()
    setVideoFormat(other.pixelBuffer, primaries: 1, transfer: 1, matrix: 6, range: 2)
    let result = try ImageCapture.render(other, request: .init())
    XCTAssertEqual(result.metadata.sourceVideoMetadata.colorRange, 2)
    XCTAssertEqual(result.metadata.sourceVideoMetadata.matrixCoefficients, 6)
    XCTAssertEqual(result.metadata.colorInterpretation.range, 1)
    XCTAssertEqual(result.metadata.colorInterpretation.conflictingFields, [.matrix, .range])
  }
  func testPNGAndJPEGKeepFrozenCaptionCombination() async throws {
    let caption = try await CaptionInformationTests.result()
    let superimpose = try await CaptionInformationTests.result(plane: .superimpose)
    let receipt = AppliedCaptionSnapshot(
      scope: caption.key.scope, sequence: 77,
      results: [caption, superimpose], position: caption.position)
    let empty = try rgba(
      ImageCapture.render(source(width: 720, height: 480), request: .init()).image)
    for encoding in [ImageEncoding.png, .jpeg(quality: 1)] {
      let value = try source(width: 720, height: 480, captions: receipt)
      let captured = try ImageCapture.render(value, request: .init(sdrVideo: encoding))
      XCTAssertEqual(captured.captions?.sequence, 77)
      XCTAssertEqual(captured.captions?.caption.text, receipt.caption.text)
      XCTAssertEqual(captured.captions?.superimpose.text, receipt.superimpose.text)
      XCTAssertNotEqual(try rgba(captured.image), empty)
      XCTAssertNotNil(captured.encodedData)
    }
  }
  @OutputActor func testDisplayCaptureMatchesVideoRasterAfterResize() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let time = CMTime(value: 3, timescale: 1)
    backend.onVideoSample = { [weak backend] sample in
      if CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), time) <= 0 {
        backend?.displayedSample = sample
      }
    }
    let worker = MediaWorker()
    let session = PlaybackSession(output: AppleOutput(backend: backend), workerFactory: { worker })
    addTeardownBlock { await session.stop() }
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-two-planes.ts"))))
    try await session.setCaptionSettings(
      .init(fonts: .init(families: ["Hiragino Mincho ProN"])), for: .caption)
    try await session.setCaptionResolution(.display)
    let registration = session.captionDisplayRegistration.reserve()
    try await session.play()
    let decodeDeadline = ContinuousClock.now + .seconds(3)
    while !worker.hasReachedEnd && ContinuousClock.now < decodeDeadline { await Task.yield() }
    backend.currentTime = time
    _ = await session.pump()
    let displayed = try XCTUnwrap(backend.displayedSample)
    backend.currentTime = CMSampleBufferGetPresentationTimeStamp(displayed)
    _ = await session.pump()

    func waitForCaptions(at size: CGSize) async throws {
      let deadline = ContinuousClock.now + .seconds(3)
      while ContinuousClock.now < deadline {
        let receipt = await session.captionInformation()
        if receipt.caption.image?.size == size, receipt.superimpose.image?.size == size { return }
        try await Task.sleep(for: .milliseconds(10))
      }
      let receipt = await session.captionInformation()
      XCTAssertEqual(receipt.caption.image?.size, size)
      XCTAssertEqual(receipt.superimpose.image?.size, size)
    }

    let request = ImageCaptureRequest(framePolicy: .displayedOnly)
    var displayCaptures: [CapturedImage] = []
    var enlargedPixels: Data?
    let enlargedRequest = ImageCaptureRequest(minimumOutputHeight: 720, framePolicy: .displayedOnly)
    for (index, size) in [CGSize(width: 80, height: 64), CGSize(width: 119, height: 44)]
      .enumerated()
    {
      await session.updateCaptionDisplay(
        token: registration, sequence: UInt64(index + 1),
        geometry: .init(pointSize: size, backingScale: 1))
      try await waitForCaptions(at: size)
      let captured: CapturedImage
      do { captured = try await session.captureImage(request) } catch {
        return XCTFail(
          "Capture at \(backend.currentTime.seconds), video \(backend.videoPTS.count): \(error)")
      }
      XCTAssertEqual(captured.metadata.captionStatus, .applied)
      XCTAssertEqual(captured.captions?.caption.image?.size, size)
      XCTAssertEqual(captured.captions?.superimpose.image?.size, size)
      displayCaptures.append(captured)
      let enlarged = try await session.captureImage(enlargedRequest)
      XCTAssertEqual(enlarged.image.height, 720)
      XCTAssertEqual(enlarged.captions?.caption.image?.size, size)
      XCTAssertEqual(enlarged.captions?.superimpose.image?.size, size)
      let pixels = try rgba(enlarged.image)
      if let enlargedPixels {
        XCTAssertTrue(
          pixels == enlargedPixels, "Captures must be independent of the display raster")
      }
      enlargedPixels = pixels
    }

    let bare = try await session.captureImage(
      .init(includeCaptions: false, framePolicy: .displayedOnly))
    XCTAssertEqual(bare.metadata.captionStatus, .notRequested)
    XCTAssertNil(bare.captions)
    try await session.setCaptionResolution(.video)
    try await waitForCaptions(at: CGSize(width: bare.image.width, height: bare.image.height))
    let videoCapture = try await session.captureImage(request)
    let videoPixels = try rgba(videoCapture.image)
    XCTAssertFalse(
      try rgba(bare.image) == videoPixels, "The video-resolution render must contain captions")
    for captured in displayCaptures {
      XCTAssertEqual(captured.metadata.identity, videoCapture.metadata.identity)
      XCTAssertEqual(
        captured.captions?.caption.documentSerial, videoCapture.captions?.caption.documentSerial)
      XCTAssertEqual(
        captured.captions?.superimpose.documentSerial,
        videoCapture.captions?.superimpose.documentSerial)
      XCTAssertTrue(
        try rgba(captured.image) == videoPixels, "Capture should use the video-resolution pixels")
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
    guard
      case .ready(let geometry) = CaptionResolutionResolver.resolve(
        resolution: .display, fit: .fit, video: .init(width: 64, height: 48),
        display: .init(pointSize: image.size, backingScale: 1))
    else { return XCTFail("display caption geometry is unavailable") }
    let receipt = AppliedCaptionSnapshot(
      scope: CaptionScope(generation: 1, revision: 1), sequence: 1, image: image,
      position: nil,
      geometry: geometry)
    let actual = try ImageCapture.render(source(captions: receipt), request: .init()).image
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
      held.append(try ImageCapture.render(source(budget: budget), request: .init(sdrVideo: .png)))
    }
    XCTAssertEqual(budget.usage.owners, 4)
    XCTAssertThrowsError(try source(budget: budget)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .busy)
    }
    held.removeAll()
    XCTAssertEqual(budget.usage.owners, 0)
    XCTAssertEqual(budget.usage.bytes, 0)
    _ = try ImageCapture.render(source(budget: budget), request: .init(sdrVideo: .png))
  }
  func testPNGAndJPEGPreserveOwnedRasterAndSRGB() throws {
    for encoding in [ImageEncoding.png, .jpeg(quality: 1)] {
      let captured = try ImageCapture.render(source(), request: .init(sdrVideo: encoding))
      let data = try XCTUnwrap(captured.encodedData)
      let decoded = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
      let image = try XCTUnwrap(CGImageSourceCreateImageAtIndex(decoded, 0, nil))
      XCTAssertEqual(image.width, captured.image.width)
      XCTAssertEqual(image.height, captured.image.height)
      XCTAssertEqual(captured.metadata.outputColor, .sRGB)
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
      let captured = try ImageCapture.render(source(budget: budget), request: .init(sdrVideo: .png))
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
    let captured = try ImageCapture.render(value, request: .init())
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
      return try ImageCapture.render(value, request: .init(sdrVideo: .png))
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
    let image = try ImageCapture.render(value, request: .init(sdrVideo: .png)).image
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
      let captured = try ImageCapture.render(value, request: .init(sdrVideo: .jpeg(quality: 1)))
      let bytes = try XCTUnwrap(captured.image.dataProvider?.data) as Data
      let offset = 8 * captured.image.bytesPerRow + 8 * 4
      XCTAssertGreaterThanOrEqual(bytes[offset], 243)
      XCTAssertLessThanOrEqual(bytes[offset + 1], 12)
      XCTAssertLessThanOrEqual(bytes[offset + 2], 12)
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.matrixCoefficients, UInt16(matrix))
      XCTAssertEqual(captured.metadata.sourceVideoMetadata.colorRange, full ? 2 : 1)
    }
  }
  func testVideoDeclaringNoColorIsConvertedAsBT709AndReportedUnknown() throws {
    let value = try source()
    let pixel = value.pixelBuffer
    removeColorAttachments(pixel)
    setVideoFormat(pixel, primaries: -1, transfer: -1, matrix: -1, range: 0)
    // BT.709 red; read as BT.601 its green channel is far from zero.
    CVPixelBufferLockBaseAddress(pixel, [])
    let luma = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
    memset(luma, 63, CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) * 48)
    let chroma = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 1))
      .assumingMemoryBound(to: UInt8.self)
    for offset in stride(from: 0, to: CVPixelBufferGetBytesPerRowOfPlane(pixel, 1) * 24, by: 2) {
      chroma[offset] = 102
      chroma[offset + 1] = 240
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    let captured = try ImageCapture.render(value, request: .init(sdrVideo: .png))
    let bytes = try XCTUnwrap(captured.image.dataProvider?.data) as Data
    let offset = 8 * captured.image.bytesPerRow + 8 * 4
    XCTAssertGreaterThanOrEqual(bytes[offset], 243)
    XCTAssertLessThanOrEqual(bytes[offset + 1], 12)
    XCTAssertLessThanOrEqual(bytes[offset + 2], 12)
    XCTAssertEqual(captured.metadata.outputColor, .sRGB)
    let reported = captured.metadata.sourceVideoMetadata
    XCTAssertNil(reported.colorPrimaries)
    XCTAssertNil(reported.transferCharacteristics)
    XCTAssertNil(reported.matrixCoefficients)
    XCTAssertNil(reported.colorRange)
    XCTAssertEqual(reported.colorEvidence, .unknown)
  }
  func testPartlyKnownOrUnrecordedColorUsesBT709ForMissingFields() throws {
    let partial = try source()
    removeColorAttachments(partial.pixelBuffer)
    setVideoFormat(partial.pixelBuffer, primaries: -1, transfer: -1, matrix: 1)
    let attached = try source()
    CVBufferRemoveAttachment(attached.pixelBuffer, kCVImageBufferColorPrimariesKey)
    CVBufferRemoveAttachment(attached.pixelBuffer, kCVImageBufferTransferFunctionKey)
    setVideoFormat(attached.pixelBuffer, primaries: -1, transfer: -1, matrix: -1)
    let unrecorded = try source()
    removeColorAttachments(unrecorded.pixelBuffer)
    CVBufferRemoveAttachment(unrecorded.pixelBuffer, "org.libkirino.video-format" as CFString)
    for value in [partial, attached, unrecorded] {
      XCTAssertEqual(try ImageCapture.render(value, request: .init()).metadata.outputColor, .sRGB)
    }
  }
  func testColorResolutionKeepsDeclaredValuesSeparateFromCanonicalTags() throws {
    let pixel = try source().pixelBuffer
    setVideoFormat(pixel, primaries: -1, transfer: 14, matrix: 5, range: 2)
    ImageVideoMetadata.apply(
      CapturedImageColorInterpretation(
        primaries: 1, transfer: 14, matrix: 5, range: 2,
        inferredFields: [], conflictingFields: []), to: pixel)
    let color = try ImageVideoMetadata.resolveColor(pixel)
    XCTAssertEqual(color.primaries, 1)
    XCTAssertEqual(color.transfer, 14)
    XCTAssertEqual(color.matrix, 5)
    XCTAssertEqual(color.range, 1)
    XCTAssertEqual(color.inferredFields, [.primaries])
    XCTAssertEqual(color.conflictingFields, [.range])
    let original = try ImageVideoMetadata.read(pixel).0
    XCTAssertNil(original.colorPrimaries)
    XCTAssertEqual(original.transferCharacteristics, 14)
    XCTAssertEqual(original.matrixCoefficients, 5)
    XCTAssertEqual(original.colorRange, 2)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
      kCVImageBufferTransferFunction_ITU_R_709_2 as String)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil) as? String,
      kCVImageBufferYCbCrMatrix_ITU_R_601_4 as String)
  }
  private func removeColorAttachments(_ pixel: CVPixelBuffer) {
    for key in [
      kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
      kCVImageBufferYCbCrMatrixKey,
    ] { CVBufferRemoveAttachment(pixel, key) }
  }
  private func setVideoFormat(
    _ pixel: CVPixelBuffer, primaries: Int, transfer: Int, matrix: Int, range: Int = 1
  ) {
    CVBufferSetAttachment(
      pixel, "org.libkirino.video-format" as CFString,
      ["primaries": primaries, "transfer": transfer, "matrix": matrix, "range": range]
        as CFDictionary,
      .shouldPropagate)
  }
  /// A uniform 10-bit limited-range HLG frame; `code` is the luma code, chroma is neutral.
  private func hlgSource(
    code: UInt16, chroma: (cb: UInt16, cr: UInt16) = (512, 512),
    transfer: CFString = kCVImageBufferTransferFunction_ITU_R_2100_HLG,
    width: Int = 64, height: Int = 48, budget: PresentationBudget = PresentationBudget(),
    captions: AppliedCaptionSnapshot? = nil
  ) throws -> (DisplayImageSource, CVPixelBuffer) {
    let pixel = try XCTUnwrap(
      CMSampleBufferGetImageBuffer(
        ImageSamples.video(
          width: width, height: height,
          pixelFormat: kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)))
    CVPixelBufferLockBaseAddress(pixel, [])
    for (plane, values) in [(0, [code]), (1, [chroma.cb, chroma.cr])] {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
        .assumingMemoryBound(to: UInt16.self)
      let count =
        CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
        * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2
      if Set(values).count == 1 {
        base.update(repeating: values[0] << 6, count: count)
      } else {
        for index in 0..<count { base[index] = values[index % values.count] << 6 }
      }
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    CVBufferSetAttachment(
      pixel, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020,
      .shouldPropagate)
    CVBufferSetAttachment(pixel, kCVImageBufferTransferFunctionKey, transfer, .shouldPropagate)
    CVBufferSetAttachment(
      pixel, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020,
      .shouldPropagate)
    var description: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescriptionOut: &description), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30), presentationTimeStamp: .zero,
      decodeTimeStamp: .invalid)
    var made: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescription: try XCTUnwrap(description),
        sampleTiming: &timing, sampleBufferOut: &made), noErr)
    let sample = try XCTUnwrap(made)
    let source = PlaybackSourceID(value: 7)
    let identity = PresentationIdentity(
      scope: PresentationScope(sourceID: source, generation: 1, epoch: 0), nativeEpoch: 0,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: PlaybackTrackID(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
    let copy = try ImageCapture.copy(
      ObservedVideo(
        pixelBuffer: pixel, sample: sample, identity: identity, output: .normal,
        stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10)),
      captions: captions, budget: budget)
    return (copy, pixel)
  }
  private func hlgSignal(_ image: CGImage) throws -> Float { try hlgRGB(image)[0] }
  private func hlgRGB(_ image: CGImage) throws -> [Float] {
    try hdrRGB(image, spaceName: CGColorSpace.itur_2100_HLG)
  }
  private func hdrRGB(_ image: CGImage, spaceName: CFString) throws -> [Float] {
    let space = try XCTUnwrap(CGColorSpace(name: spaceName))
    var pixels = [Float16](repeating: 0, count: image.width * image.height * 4)
    try pixels.withUnsafeMutableBytes { bytes in
      let context = try XCTUnwrap(
        CGContext(
          data: bytes.baseAddress, width: image.width, height: image.height,
          bitsPerComponent: 16, bytesPerRow: image.width * 8, space: space,
          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
            | CGBitmapInfo.floatComponents.rawValue
            | CGBitmapInfo.byteOrder16Little.rawValue))
      context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
    }
    let center = (image.height / 2 * image.width + image.width / 2) * 4
    return (0..<3).map { Float(pixels[center + $0]) }
  }
  func testHLGSourceIsATenBitHLGImageAndHEIF() throws {
    let (value, _) = try hlgSource(code: 721)
    let captured = try ImageCapture.render(
      value, request: .init(hdrVideo: .preserve(.heif(quality: 1))))
    XCTAssertEqual(captured.metadata.outputColor, .hlg)
    XCTAssertEqual(captured.image.bitsPerComponent, 10)
    XCTAssertEqual(
      captured.image.colorSpace?.name, CGColorSpace.itur_2100_HLG)
    XCTAssertEqual(try hlgSignal(captured.image), 0.75, accuracy: 0.005)
    let data = try XCTUnwrap(captured.encodedData)
    let decoded = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
    let properties = try XCTUnwrap(
      CGImageSourceCopyPropertiesAtIndex(decoded, 0, nil) as? [String: Any])
    XCTAssertEqual(properties[kCGImagePropertyDepth as String] as? Int, 10)
    let image = try XCTUnwrap(
      CGImageSourceCreateImageAtIndex(
        decoded, 0, [kCGImageSourceDecodeRequest: kCGImageSourceDecodeToHDR] as CFDictionary))
    XCTAssertEqual(try hlgSignal(image), 0.75, accuracy: 0.005)
  }
  func testMappedHLGVideoTakesEverySDREncoding() throws {
    for encoding in [ImageEncoding.png, .jpeg(quality: 1), .heif(quality: 1)] {
      let mapped = try ImageCapture.render(
        hlgSource(code: 721).0, request: .init(hdrVideo: .sdr(encoding)))
      XCTAssertEqual(mapped.metadata.outputColor, .sRGBMappedFromHLG)
      XCTAssertEqual(mapped.encoding, encoding)
      XCTAssertNotNil(mapped.encodedData)
    }
  }
  func testSDRMappingKeepsMidtonesAndCompressesHighlightsWithTheFixedCurve() throws {
    // HLG 50%, 75% and 100% are linear 0.25, 1.0 and 4.93; the curve leaves 0.25
    // and maps 1.0 to 0.90 and 4.93 to 0.99 before sRGB encoding.
    for (code, expected) in [(502 as UInt16, 137.0), (721, 243.5), (940, 254.0)] {
      let (value, original) = try hlgSource(code: code)
      let captured = try ImageCapture.render(value, request: .init(hdrVideo: .sdr(nil)))
      XCTAssertEqual(captured.metadata.outputColor, .sRGBMappedFromHLG)
      XCTAssertEqual(captured.image.bitsPerComponent, 8)
      let pixels = try rgba(captured.image)
      let center = (captured.image.height / 2 * captured.image.width + captured.image.width / 2) * 4
      for channel in 0..<3 {
        XCTAssertEqual(Double(pixels[center + channel]), expected, accuracy: 2, "code \(code)")
      }
      XCTAssertEqual(
        CVBufferCopyAttachment(original, kCVImageBufferTransferFunctionKey, nil) as? String,
        kCVImageBufferTransferFunction_ITU_R_2100_HLG as String, "source sample unchanged")
    }
  }
  func testHLGColorKeepsChannelOrderInEveryOutput() throws {
    let red = (cb: UInt16(400), cr: UInt16(700))
    let captured = try ImageCapture.render(
      hlgSource(code: 400, chroma: red).0,
      request: .init(hdrVideo: .preserve(.heif(quality: 1))))
    let direct = try hlgRGB(captured.image)
    XCTAssertGreaterThan(direct[0], direct[2] + 0.2)
    let data = try XCTUnwrap(captured.encodedData)
    let decoded = try XCTUnwrap(
      CGImageSourceCreateImageAtIndex(
        XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil)), 0, nil))
    for (value, expected) in zip(try hlgRGB(decoded), direct) {
      XCTAssertEqual(value, expected, accuracy: 0.01)
    }
    let mapped = try ImageCapture.render(
      hlgSource(code: 400, chroma: red).0, request: .init(hdrVideo: .sdr(nil)))
    let pixels = try rgba(mapped.image)
    let center = (mapped.image.height / 2 * mapped.image.width + mapped.image.width / 2) * 4
    XCTAssertGreaterThan(Int(pixels[center]), Int(pixels[center + 2]) + 50)
  }
  /// Writes a diagonal luma ramp and varying chroma so that band seams would show.
  private func fillPattern(_ pixel: CVPixelBuffer) throws {
    let ten =
      CVPixelBufferGetPixelFormatType(pixel)
      == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
    CVPixelBufferLockBaseAddress(pixel, [])
    defer { CVPixelBufferUnlockBaseAddress(pixel, []) }
    for plane in 0..<2 {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
      let row = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
      let width = CVPixelBufferGetWidthOfPlane(pixel, plane) * (plane == 0 ? 1 : 2)
      for y in 0..<CVPixelBufferGetHeightOfPlane(pixel, plane) {
        for x in 0..<width {
          let value = plane == 0 ? 16 + (x + 3 * y) % 220 : 64 + (x * 7 + y * 5) % 128
          if ten {
            base.advanced(by: y * row).assumingMemoryBound(to: UInt16.self)[x] =
              UInt16(value * 4) << 6
          } else {
            base.advanced(by: y * row).assumingMemoryBound(to: UInt8.self)[x] =
              UInt8(value)
          }
        }
      }
    }
  }
  private func raster(_ image: CGImage) throws -> Data {
    try XCTUnwrap(image.dataProvider?.data as Data?)
  }
  func testBandedRenderMatchesOneRenderAcrossColorAndGeometry() throws {
    let caption = AppliedCaptionSnapshot(
      scope: .init(generation: 1, revision: 1), sequence: 1,
      image: try YUVReference.overlay(), position: nil)
    for request in [ImageCaptureRequest(), .init(hdrVideo: .sdr(nil))] {
      for hlg in [false, true] {
        func make() throws -> DisplayImageSource {
          let value =
            hlg
            ? try hlgSource(code: 600, width: 96, height: 70).0
            : try source(
              width: 96, height: 70, sar: (4, 3),
              aperture: CGSize(width: 90, height: 66), captions: caption)
          try fillPattern(value.pixelBuffer)
          return value
        }
        let banded = try ImageCapture.render(
          make(), request: request, bandRows: 7)
        let whole = try ImageCapture.render(
          make(), request: request, bandRows: 4096)
        XCTAssertEqual(banded.image.width, whole.image.width)
        XCTAssertEqual(
          try raster(banded.image), try raster(whole.image),
          "hlg \(hlg) \(request.hdrVideo)")
      }
    }
  }
  func testEightKCapturesAtFullSize() throws {
    let budget = PresentationBudget()
    let hlg = try ImageCapture.render(
      hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0,
      request: .init(hdrVideo: .preserve(.heif(quality: 0.8))))
    XCTAssertEqual(hlg.metadata.outputColor, .hlg)
    XCTAssertEqual([hlg.image.width, hlg.image.height], [7680, 4320])
    XCTAssertNotNil(hlg.encodedData)
    for encoding in [ImageEncoding.png, .jpeg(quality: 0.8), .heif(quality: 0.8)] {
      for hdr in [false, true] {
        let value =
          hdr
          ? try hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0
          : try source(width: 7680, height: 4320, budget: budget)
        let captured = try ImageCapture.render(
          value, request: .init(sdrVideo: encoding, hdrVideo: .sdr(encoding)))
        XCTAssertEqual([captured.image.width, captured.image.height], [7680, 4320])
        let data = try XCTUnwrap(captured.encodedData)
        let decoded = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
        let properties = try XCTUnwrap(
          CGImageSourceCopyPropertiesAtIndex(decoded, 0, nil) as? [String: Any])
        XCTAssertEqual(properties[kCGImagePropertyPixelWidth as String] as? Int, 7680)
      }
    }
  }
  func testOneEightKCaptureFitsBesideARetainedEightKImageButTwoDoNot() throws {
    let budget = PresentationBudget()
    let heif = ImageCaptureRequest(hdrVideo: .preserve(.heif(quality: 0.8)))
    let held = try ImageCapture.render(
      hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0, request: heif)
    XCTAssertLessThan(budget.usage.bytes, 160 << 20, "only the raster and HEIF stay")
    let next = try ImageCapture.render(
      hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0, request: heif)
    withExtendedLifetime(next) {}
    let waiting = try hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0
    let rendering = try hlgSource(code: 600, width: 7680, height: 4320, budget: budget).0
    XCTAssertThrowsError(try ImageCapture.render(rendering, request: heif)) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .limit)
    }
    withExtendedLifetime((held, waiting)) {}
  }

  func testEightKPQCaptureFitsWithOneRetainedImage() throws {
    let budget = PresentationBudget()
    let pq = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
    let request = ImageCaptureRequest(hdrVideo: .preserve(.heif(quality: 0.8)))
    func source() throws -> DisplayImageSource {
      try hlgSource(code: 573, transfer: pq, width: 7680, height: 4320, budget: budget).0
    }
    var held: CapturedImage? = try ImageCapture.render(source(), request: request)
    XCTAssertEqual(held?.metadata.outputColor, .pq)
    XCTAssertEqual(budget.usage.owners, 1)
    let next = try ImageCapture.render(source(), request: request)
    let data = try XCTUnwrap(next.encodedData)
    let reader = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
    let properties = try XCTUnwrap(
      CGImageSourceCopyPropertiesAtIndex(reader, 0, nil) as? [String: Any])
    XCTAssertEqual(properties[kCGImagePropertyDepth as String] as? Int, 10)
    XCTAssertEqual(properties[kCGImagePropertyPixelWidth as String] as? Int, 7680)
    held = nil
    XCTAssertEqual(budget.usage.owners, 1)
    let sdr = try ImageCapture.render(source(), request: .init(hdrVideo: .sdr(.heif(quality: 0.8))))
    XCTAssertEqual([sdr.image.width, sdr.image.height], [7680, 4320])
    XCTAssertEqual(sdr.metadata.outputColor, .sRGBMappedFromPQ)
    withExtendedLifetime(next) {}
  }
  func testEncodedOutputIsReservedAtItsActualSize() throws {
    let budget = PresentationBudget()
    let captured = try ImageCapture.render(
      hlgSource(code: 600, width: 1920, height: 1080, budget: budget).0,
      request: .init(hdrVideo: .preserve(.heif(quality: 0.8))))
    let data = try XCTUnwrap(captured.encodedData)
    XCTAssertEqual(budget.usage.bytes, 1920 * 1080 * 4 + data.count)
  }
  private func type(_ captured: CapturedImage) throws -> String? {
    CGImageSourceGetType(
      try XCTUnwrap(
        CGImageSourceCreateWithData(try XCTUnwrap(captured.encodedData) as CFData, nil)))
      as String?
  }
  func testSDRAndHLGVideoEachUseTheirOwnInstruction() throws {
    let heifForHDR = ImageCaptureRequest(
      sdrVideo: .jpeg(quality: 0.9), hdrVideo: .sdr(.heif(quality: 0.9)))
    let sdr = try ImageCapture.render(source(), request: heifForHDR)
    XCTAssertEqual(sdr.metadata.outputColor, .sRGB)
    XCTAssertEqual(sdr.encoding, .jpeg(quality: 0.9))
    XCTAssertEqual(try type(sdr), "public.jpeg")
    let mapped = try ImageCapture.render(hlgSource(code: 721).0, request: heifForHDR)
    XCTAssertEqual(mapped.metadata.outputColor, .sRGBMappedFromHLG)
    XCTAssertEqual(mapped.encoding, .heif(quality: 0.9))
    XCTAssertEqual(try type(mapped), "public.heic")
    XCTAssertEqual(mapped.image.bitsPerComponent, 8)

    let jpegForHDR = ImageCaptureRequest(
      sdrVideo: .heif(quality: 0.9), hdrVideo: .sdr(.jpeg(quality: 0.9)))
    XCTAssertEqual(try type(ImageCapture.render(source(), request: jpegForHDR)), "public.heic")
    XCTAssertEqual(
      try type(ImageCapture.render(hlgSource(code: 721).0, request: jpegForHDR)),
      "public.jpeg")

    let keepHDR = ImageCaptureRequest(
      sdrVideo: .jpeg(quality: 0.9), hdrVideo: .preserve(.heif(quality: 0.9)))
    let hlg = try ImageCapture.render(hlgSource(code: 721).0, request: keepHDR)
    XCTAssertEqual(hlg.metadata.outputColor, .hlg)
    XCTAssertEqual(hlg.encoding, .heif(quality: 0.9))
    XCTAssertEqual(try type(hlg), "public.heic")
    XCTAssertEqual(try type(ImageCapture.render(source(), request: keepHDR)), "public.jpeg")

    let unencoded = try ImageCapture.render(
      hlgSource(code: 721).0, request: .init(sdrVideo: .png))
    XCTAssertEqual(unencoded.metadata.outputColor, .hlg, "HLG is kept by default")
    XCTAssertNil(unencoded.encodedData)
    XCTAssertNil(unencoded.encoding)
    for request in [
      ImageCaptureRequest(hdrVideo: .preserve(.heif(quality: 2))),
      .init(hdrVideo: .sdr(.jpeg(quality: .nan))),
      .init(sdrVideo: .heif(quality: -1)),
    ] {
      XCTAssertThrowsError(try request.validate()) {
        XCTAssertEqual($0 as? ImageCaptureFailure, .invalidRequest)
      }
    }
  }
  func testTransfersSharingTheBT709FunctionAreNotContradictions() throws {
    for transfer in [1, 6, 14, 15] {
      let value = try source()
      CVBufferSetAttachment(
        value.pixelBuffer, "org.libkirino.video-format" as CFString,
        ["primaries": 1, "transfer": transfer, "matrix": 1, "range": 1] as CFDictionary,
        .shouldPropagate)
      XCTAssertEqual(
        try ImageCapture.render(value, request: .init(sdrVideo: .jpeg(quality: 0.9)))
          .metadata.outputColor, .sRGB, "transfer \(transfer)")
    }
    let hlg = try source()
    CVBufferSetAttachment(
      hlg.pixelBuffer, "org.libkirino.video-format" as CFString,
      ["primaries": 1, "transfer": 18, "matrix": 1, "range": 1] as CFDictionary,
      .shouldPropagate)
    XCTAssertThrowsError(try ImageCapture.render(hlg, request: .init())) {
      XCTAssertEqual($0 as? ImageCaptureFailure, .unsupportedColorMetadata)
    }
  }
  func testBT2020SDRVideoIsAnSRGBImage() throws {
    let (value, _) = try hlgSource(
      code: 502, transfer: kCVImageBufferTransferFunction_ITU_R_2020)
    let captured = try ImageCapture.render(value, request: .init(sdrVideo: .png))
    XCTAssertEqual(captured.metadata.outputColor, .sRGB)
  }
  private func fillPatch(_ pixel: CVPixelBuffer, luma: Int32, cb: UInt8, cr: UInt8) throws {
    XCTAssertEqual(CVPixelBufferLockBaseAddress(pixel, []), kCVReturnSuccess)
    defer { CVPixelBufferUnlockBaseAddress(pixel, []) }
    let y = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
    let uv = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 1))
      .assumingMemoryBound(to: UInt8.self)
    memset(
      y, luma,
      CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) * CVPixelBufferGetHeightOfPlane(pixel, 0))
    let count =
      CVPixelBufferGetBytesPerRowOfPlane(pixel, 1) * CVPixelBufferGetHeightOfPlane(pixel, 1)
    for index in stride(from: 0, to: count, by: 2) {
      uv[index] = cb
      uv[index + 1] = cr
    }
  }
  func testBT601MatrixAliasesRenderTheSameRed() throws {
    let value = try source(width: 1280, height: 720)
    let pixel = value.pixelBuffer
    try fillPatch(pixel, luma: 81, cb: 90, cr: 240)
    setVideoFormat(pixel, primaries: 1, transfer: 1, matrix: 5)
    let captured = try ImageCapture.render(value, request: .init())
    let bytes = try XCTUnwrap(captured.image.dataProvider?.data) as Data
    XCTAssertGreaterThanOrEqual(bytes[0], 243)
    XCTAssertLessThanOrEqual(bytes[1], 12)
    XCTAssertLessThanOrEqual(bytes[2], 12)
    XCTAssertEqual(captured.metadata.sourceVideoMetadata.matrixCoefficients, 5)
  }
  func testXVYCCCaptureRetainsNegativeSignalUntilSRGBConversion() throws {
    let value = try source()
    let pixel = value.pixelBuffer
    try fillPatch(pixel, luma: 48, cb: 0, cr: 220)
    setVideoFormat(pixel, primaries: 6, transfer: 11, matrix: 6)
    let captured = try ImageCapture.render(value, request: .init(sdrVideo: .png))
    let bytes = try XCTUnwrap(captured.image.dataProvider?.data) as Data
    // H.273 signed inverse transfer and SMPTE C to sRGB conversion.
    XCTAssertEqual(Double(bytes[0]), 185, accuracy: 2)
    XCTAssertEqual(Double(bytes[1]), 21, accuracy: 2)
    XCTAssertEqual(bytes[2], 0)
    XCTAssertEqual(captured.metadata.sourceVideoMetadata.transferCharacteristics, 11)
    XCTAssertEqual(captured.metadata.outputColor, .sRGB)
  }
  func testPQCapturePreservesTenBitImage() throws {
    let (value, _) = try hlgSource(
      code: 573, transfer: kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ)
    let captured = try ImageCapture.render(
      value, request: .init(hdrVideo: .preserve(.heif(quality: 1))))
    XCTAssertEqual(captured.image.bitsPerComponent, 10)
    XCTAssertEqual(captured.image.colorSpace?.name, CGColorSpace.itur_2100_PQ)
    XCTAssertEqual(captured.metadata.sourceVideoMetadata.transferCharacteristics, 16)
    let expectedSignal = Float(573 - 64) / 876
    XCTAssertEqual(
      try hdrRGB(captured.image, spaceName: CGColorSpace.itur_2100_PQ)[0],
      expectedSignal, accuracy: 0.004)
    let data = try XCTUnwrap(captured.encodedData)
    let source = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
    let properties = try XCTUnwrap(
      CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [String: Any])
    XCTAssertEqual(properties[kCGImagePropertyDepth as String] as? Int, 10)
    let decoded = try XCTUnwrap(
      CGImageSourceCreateImageAtIndex(
        source, 0, [kCGImageSourceDecodeRequest: kCGImageSourceDecodeToHDR] as CFDictionary))
    XCTAssertEqual(
      try hdrRGB(decoded, spaceName: CGColorSpace.itur_2100_PQ)[0],
      expectedSignal, accuracy: 0.004)
  }

  func testPQMapsAbsoluteLuminanceToEverySDREncoding() throws {
    let pq = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
    for encoding in [ImageEncoding.png, .jpeg(quality: 1), .heif(quality: 1)] {
      let value = try hlgSource(code: 573, transfer: pq).0
      let captured = try ImageCapture.render(value, request: .init(hdrVideo: .sdr(encoding)))
      XCTAssertEqual(captured.metadata.outputColor, .sRGBMappedFromPQ)
      XCTAssertEqual(captured.encoding, encoding)
      let source = try XCTUnwrap(
        CGImageSourceCreateWithData(
          try XCTUnwrap(captured.encodedData) as CFData, nil))
      let image = try XCTUnwrap(CGImageSourceCreateImageAtIndex(source, 0, nil))
      XCTAssertEqual(Double(try rgba(image)[0]), 243.5, accuracy: 3)
    }
    for (code, nits) in [(64, 0.0), (509, 100), (573, 203), (723, 1000), (855, 4000)] {
      let value = try hlgSource(code: UInt16(code), transfer: pq).0
      let captured = try ImageCapture.render(value, request: .init(hdrVideo: .sdr(nil)))
      let linear = nits / 203
      let excess = linear - 0.8
      let mapped = excess > 0 ? 0.8 + excess / (1 + excess / 0.2) : linear
      let signal = mapped <= 0.0031308 ? 12.92 * mapped : 1.055 * pow(mapped, 1 / 2.4) - 0.055
      for channel in try rgba(captured.image).prefix(3) {
        XCTAssertEqual(Double(channel), 255 * signal, accuracy: 2, "\(nits) cd/m²")
      }
    }
  }

  func testPQCaptureCaptionWhiteIs203Nits() throws {
    let white = Data(repeating: 255, count: 4)
    let patch = try XCTUnwrap(
      CGImage(
        width: 1, height: 1, bitsPerComponent: 8,
        bitsPerPixel: 32, bytesPerRow: 4, space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: XCTUnwrap(CGDataProvider(data: white as CFData)), decode: nil,
        shouldInterpolate: false, intent: .defaultIntent))
    let size = CGSize(width: 64, height: 48)
    let overlay = CaptionImage(
      start: .invalid, end: .invalid, size: size,
      regions: [.init(rect: CGRect(origin: .zero, size: size), image: patch)])
    let receipt = AppliedCaptionSnapshot(
      scope: .init(generation: 1, revision: 1), sequence: 2,
      image: overlay, position: nil)
    let value = try hlgSource(
      code: 64, transfer: kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
      captions: receipt
    ).0
    let captured = try ImageCapture.render(value, request: .init())
    XCTAssertEqual(
      try hdrRGB(captured.image, spaceName: CGColorSpace.itur_2100_PQ)[0],
      Float(573 - 64) / 876, accuracy: 0.004)
  }

  func testPQToneMappingKeepsRowsAcrossBands() throws {
    func stripe() throws -> DisplayImageSource {
      let result = try hlgSource(
        code: 64, transfer: kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
      ).0
      let pixel = result.pixelBuffer
      CVPixelBufferLockBaseAddress(pixel, [])
      defer { CVPixelBufferUnlockBaseAddress(pixel, []) }
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
        .assumingMemoryBound(to: UInt16.self)
      let stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) / MemoryLayout<UInt16>.size
      for row in 0..<24 { base.advanced(by: row * stride).update(repeating: 573 << 6, count: 64) }
      return result
    }
    let request = ImageCaptureRequest(hdrVideo: .sdr(nil))
    let bands = try ImageCapture.render(stripe(), request: request, bandRows: 7)
    let full = try ImageCapture.render(stripe(), request: request)
    let bytes = try XCTUnwrap(bands.image.dataProvider?.data) as Data
    XCTAssertEqual(bytes, try XCTUnwrap(full.image.dataProvider?.data) as Data)
    XCTAssertEqual(Double(bytes[0]), 243.5, accuracy: 2)
    XCTAssertEqual(bytes[bands.image.bytesPerRow * 47], 0)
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
