// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import IOSurface
import XCTest

@testable import KirinoPlayer

final class SDRDisplayMappingTests: XCTestCase, @unchecked Sendable {
  private func hlgSample(width: Int = 64, height: Int = 48) throws -> CMSampleBuffer {
    let pixel = try XCTUnwrap(
      CMSampleBufferGetImageBuffer(
        ImageSamples.video(
          width: width, height: height,
          pixelFormat: kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)))
    CVPixelBufferLockBaseAddress(pixel, [])
    for (plane, value) in [(0, UInt16(721)), (1, 512)] {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
      base.assumingMemoryBound(to: UInt16.self).update(
        repeating: value << 6,
        count: CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
          * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2)
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    for (key, value) in [
      (kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020),
      (kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_2100_HLG),
      (kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020),
    ] {
      CVBufferSetAttachment(pixel, key, value, .shouldPropagate)
    }
    var description: CMVideoFormatDescription?
    CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: nil, imageBuffer: pixel, formatDescriptionOut: &description)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1001, timescale: 60000),
      presentationTimeStamp: CMTime(value: 7, timescale: 1), decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    CMSampleBufferCreateReadyWithImageBuffer(
      allocator: nil, imageBuffer: pixel, formatDescription: try XCTUnwrap(description),
      sampleTiming: &timing, sampleBufferOut: &sample)
    return try XCTUnwrap(sample)
  }
  private func surfaceID(_ sample: CMSampleBuffer) -> UInt32? {
    CMSampleBufferGetImageBuffer(sample).flatMap { CVPixelBufferGetIOSurface($0) }
      .map { IOSurfaceGetID($0.takeUnretainedValue()) }
  }

  func testMappedSampleIsEightBitSDRAndPointsBackToItsSource() async throws {
    let source = try hlgSample()
    if let attachments = CMSampleBufferGetSampleAttachmentsArray(source, createIfNecessary: true)
      as? [NSMutableDictionary]
    {
      attachments.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
    }
    let converter = SDRDisplayConverter(maxBytes: 64 << 20)
    XCTAssertTrue(SDRDisplayConverter.isHLG(source))
    let mapped = try await converter.convert(DisplaySample(sample: source)).sample
    XCTAssertFalse(SDRDisplayConverter.isHLG(mapped))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(mapped))
    XCTAssertEqual(
      CVPixelBufferGetPixelFormatType(pixel), kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
      kCVImageBufferTransferFunction_sRGB as String)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferColorPrimariesKey, nil) as? String,
      kCVImageBufferColorPrimaries_ITU_R_709_2 as String)
    XCTAssertEqual(
      CMSampleBufferGetPresentationTimeStamp(mapped), CMTime(value: 7, timescale: 1))
    XCTAssertEqual(CMSampleBufferGetDuration(mapped), CMTime(value: 1001, timescale: 60000))
    let attachments =
      CMSampleBufferGetSampleAttachmentsArray(mapped, createIfNecessary: false)
      as? [[String: Any]]
    XCTAssertEqual(
      attachments?.first?[kCMSampleAttachmentKey_DisplayImmediately as String] as? Bool, true)
    CVPixelBufferLockBaseAddress(pixel, .readOnly)
    let luma = CVPixelBufferGetBaseAddressOfPlane(pixel, 0)!.load(as: UInt8.self)
    CVPixelBufferUnlockBaseAddress(pixel, .readOnly)
    // HLG 75% maps to linear 0.90, sRGB 0.955, BT.709 limited luma 16 + 219 × 0.955.
    XCTAssertEqual(Double(luma), 225, accuracy: 2)
    let presentation = OutputPresentation(
      clock: .zero, pixelBuffer: pixel, rate: 1, failed: false,
      stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 1))
    XCTAssertEqual(presentation.surfaceID, surfaceID(source))
    XCTAssertNotEqual(surfaceID(mapped), surfaceID(source))
  }

  func testPoolLimitIsBackpressureAndRecoversOnRelease() async throws {
    let width = 640
    let height = 360
    let converter = SDRDisplayConverter(maxBytes: 3 * width * height * 3 / 2)
    var held: [CMSampleBuffer] = []
    for _ in 0..<3 {
      held.append(
        try await converter.convert(DisplaySample(sample: hlgSample(width: width, height: height)))
          .sample)
    }
    do {
      _ = try await converter.convert(
        DisplaySample(sample: hlgSample(width: width, height: height)))
      XCTFail("a fourth buffer exceeded the pool")
    } catch {
      XCTAssertEqual(error as? SDRDisplayConverter.Failure, .busy)
    }
    held.removeFirst()
    let deadline = ContinuousClock.now + .seconds(2)
    var recovered = false
    while !recovered, ContinuousClock.now < deadline {
      do {
        _ = try await converter.convert(
          DisplaySample(sample: hlgSample(width: width, height: height)))
        recovered = true
      } catch SDRDisplayConverter.Failure.busy {
        try await Task.sleep(for: .milliseconds(10))
      }
    }
    XCTAssertTrue(recovered, "a released buffer returns to the pool")
    withExtendedLifetime(held) {}
  }

  func testSurfaceStillReadElsewhereIsNotReused() async throws {
    let width = 640
    let height = 360
    let converter = SDRDisplayConverter(maxBytes: 2 * width * height * 3 / 2)
    var first: CMSampleBuffer? = try await converter.convert(
      DisplaySample(sample: hlgSample(width: width, height: height))
    ).sample
    let second = try await converter.convert(
      DisplaySample(sample: hlgSample(width: width, height: height))
    ).sample
    XCTAssertTrue(
      CMSampleBufferGetFormatDescription(try XCTUnwrap(first))
        === CMSampleBufferGetFormatDescription(second), "one format description is reused")
    let surface = try XCTUnwrap(
      CMSampleBufferGetImageBuffer(try XCTUnwrap(first)).flatMap { CVPixelBufferGetIOSurface($0) }
    ).takeUnretainedValue()
    IOSurfaceIncrementUseCount(surface)
    first = nil
    do {
      _ = try await converter.convert(
        DisplaySample(sample: hlgSample(width: width, height: height)))
      XCTFail("a surface a compositor still reads was handed out")
    } catch {
      XCTAssertEqual(error as? SDRDisplayConverter.Failure, .busy)
    }
    IOSurfaceDecrementUseCount(surface)
    let reused = try await converter.convert(
      DisplaySample(sample: hlgSample(width: width, height: height))
    ).sample
    XCTAssertEqual(surfaceID(reused), IOSurfaceGetID(surface))
    withExtendedLifetime((first, second)) {}
  }

  func testTooSmallBudgetIsUnavailable() async throws {
    let converter = SDRDisplayConverter(maxBytes: 64 * 48)
    do {
      _ = try await converter.convert(DisplaySample(sample: hlgSample()))
      XCTFail("mapping without room for two buffers")
    } catch {
      XCTAssertEqual(error as? SDRDisplayConverter.Failure, .unavailable(.resourceLimit))
    }
  }

  @OutputActor
  func testActiveMappingWaitsWithoutSubmittingHLGWhenRendererIsNotReady() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.normalVideoReadyOverride = false
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))
    let source = try hlgSample()
    var samples: [CMSampleBuffer] = []
    backend.onVideoSample = { samples.append($0) }

    inputAssertEqual(
      await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .backpressure)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 0)
    XCTAssertEqual(samples.count, 0, "a readiness change must not admit unmapped HLG")

    backend.normalVideoReadyOverride = true
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .accepted)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 1)
    XCTAssertEqual(samples.count, 1)
    let mapped = try XCTUnwrap(samples.last)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(mapped))
    XCTAssertEqual(
      CVPixelBufferGetPixelFormatType(pixel), kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
      kCVImageBufferTransferFunction_sRGB as String)
    XCTAssertEqual(backend.videoPTS, [CMSampleBufferGetPresentationTimeStamp(source)])
  }

  @OutputActor
  func testMappingReadinessBackpressureRecoversStarvedVideoAndPublishesEvidence() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))
    let source = try hlgSample()
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .accepted)
    backend.displayedSample = source
    backend.normalVideoReadyOverride = false
    backend.videoResult = .backpressure
    output.setRate(1, at: CMTime(value: 10, timescale: 1))
    let flushes = backend.physicalFlushCount
    let audioFlushes = backend.audioFlushCount

    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .backpressure)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 1)
    let evidence = try XCTUnwrap(output.recoveryCache.load())
    XCTAssertEqual(evidence.enqueue, .backpressure)
    XCTAssertFalse(evidence.ready)
    XCTAssertEqual(evidence.clockSeconds, 10)
    XCTAssertNotNil(evidence.lastAcceptedEnd)
    let deadline = ContinuousClock.now + .seconds(2)
    while backend.physicalFlushCount == flushes, ContinuousClock.now < deadline {
      await Task.yield()
    }
    XCTAssertEqual(backend.physicalFlushCount, flushes + 1)
    XCTAssertTrue(backend.displayedSample === source)
    XCTAssertEqual(backend.audioFlushCount, audioFlushes)
    XCTAssertEqual(backend.currentTime, CMTime(value: 10, timescale: 1))
    XCTAssertEqual(backend.rate, 1)
    #if DEBUG
      try await Task.sleep(for: .milliseconds(1050))
      _ = output.observePresentation(output: .normal)
      XCTAssertEqual(output.diagnosticMailbox.load()?.enqueueOutcome, "backpressure")
      XCTAssertNotNil(output.diagnosticMailbox.load()?.enqueueObservedAt)
    #endif
  }

  @OutputActor
  func testMappingReadinessRefusalPreservesRendererFailure() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))
    backend.normalVideoReadyOverride = false
    backend.videoResult = .failed

    inputAssertEqual(
      await output.enqueueNormalVideo(try hlgSample(), epoch: 0, revision: 0), .failed)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 0)
    XCTAssertEqual(output.recoveryCache.load()?.enqueue, .failed)
    #if DEBUG
      XCTAssertEqual(output.diagnosticMailbox.load()?.enqueueOutcome, "failed")
    #endif
  }

  @OutputActor
  func testMappingReadinessRefusalReportsRequiresFlushBeforeNotification() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))
    let source = try hlgSample()
    backend.normalVideoReadyOverride = false
    backend.normalRequiresFlush = true
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .backpressure)
    backend.normalVideoReadyOverride = true
    backend.normalRequiresFlush = false
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .backpressure)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 0)

    inputAssertTrue(await output.setNormalActivity(.init(activity: .active, routeRevision: 0)))
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .accepted)
  }

  @OutputActor
  func testInactiveMappingLeavesHLGAdmissionToRendererDespiteNotReadyHint() async throws {
    let backend = FakeOutput()
    backend.normalVideoReadyOverride = false
    let output = AppleOutput(backend: backend)
    let source = try hlgSample()
    var received: CMSampleBuffer?
    backend.onVideoSample = { received = $0 }

    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .accepted)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 1)
    XCTAssertTrue(received === source)
  }

  @OutputActor
  func testActiveMappingPreservesStaleAndBlockedRefusalsWhenRendererIsNotReady() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    backend.normalVideoReadyOverride = false
    let output = AppleOutput(backend: backend)
    inputAssertTrue(await output.setSDRDisplay(SDRDisplayConverter(maxBytes: 64 << 20)))
    let source = try hlgSample()

    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 1, revision: 0), .stale)
    inputAssertEqual(await output.enqueueNormalVideo(source, epoch: 0, revision: 1), .stale)
    output.setRouteBlocked(true, revision: 1)
    inputAssertEqual(
      await output.enqueueNormalVideo(source, epoch: 0, revision: 0), .backpressure)
    inputAssertEqual(
      await output.enqueueNormalVideo(source, epoch: 1, revision: 1), .backpressure)
    XCTAssertEqual(backend.normalVideoEnqueueAttempts, 0)
  }

  private final class Transfers: @unchecked Sendable {
    private let lock = NSLock()
    private var values: [String?] = []
    private var immediate: [String?] = []
    func append(_ sample: CMSampleBuffer) {
      let value = CMSampleBufferGetImageBuffer(sample).flatMap {
        CVBufferCopyAttachment($0, kCVImageBufferTransferFunctionKey, nil) as? String
      }
      let attachments =
        CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
        as? [[String: Any]]
      let now =
        attachments?.first?[kCMSampleAttachmentKey_DisplayImmediately as String] as? Bool
        == true
      lock.withLock {
        values.append(value)
        if now { immediate.append(value) }
      }
    }
    var displayedImmediately: [String?] { lock.withLock { immediate } }
    var count: Int { lock.withLock { values.count } }
    func since(_ start: Int) -> [String?] { lock.withLock { Array(values[start...]) } }
  }
  private func wait(
    _ transfers: Transfers, from start: Int, for transfer: CFString
  ) async throws -> Bool {
    for _ in 0..<200 {
      if transfers.since(start).contains(transfer as String) { return true }
      try await Task.sleep(for: .milliseconds(50))
    }
    return false
  }

  func testSessionMapsHLGForAnSDRScreenAndSwitchesBackForHDR() async throws {
    let fixture = MMTPlaybackTests.fixtureURL
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let backend = await FakeOutput()
    let transfers = Transfers()
    await OutputActor.run {
      backend.autoComplete = true
      backend.onVideoSample = { transfers.append($0) }
    }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    let token = session.captionDisplayRegistration.reserve()
    await session.updateCaptionDisplay(token: token, sequence: 1, geometry: nil, dynamicRange: .sdr)
    inputAssertEqual(await session.sdrDisplayMappingState, .inactive)
    await session.setSDRDisplayMapping(.fixedCurve)
    inputAssertEqual(await session.sdrDisplayMappingState, .active)
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    let mapped = try await wait(transfers, from: 0, for: kCVImageBufferTransferFunction_sRGB)
    XCTAssertTrue(mapped, "HLG reaches an SDR screen mapped")
    XCTAssertFalse(
      transfers.since(0).contains(kCVImageBufferTransferFunction_ITU_R_2100_HLG as String),
      "no unmapped HLG while mapping is active")
    for _ in 0..<100 where await OutputActor.run({ backend.displayedSample == nil }) {
      try await Task.sleep(for: .milliseconds(20))
    }

    let image = try await session.captureImage(.init(includeCaptions: false))
    XCTAssertEqual(image.metadata.outputColor, .hlg, "capture finds the original HLG sample")

    let switched = transfers.count
    await session.updateCaptionDisplay(token: token, sequence: 2, geometry: nil, dynamicRange: .hdr)
    inputAssertEqual(await session.sdrDisplayMappingState, .inactive)
    let unmapped = try await wait(
      transfers, from: switched, for: kCVImageBufferTransferFunction_ITU_R_2100_HLG)
    XCTAssertTrue(unmapped, "an HDR screen gets HLG again")

    let back = transfers.count
    await session.setSDRDisplayMapping(.system)
    await session.updateCaptionDisplay(token: token, sequence: 3, geometry: nil, dynamicRange: .sdr)
    inputAssertEqual(await session.sdrDisplayMappingState, .inactive)
    try await Task.sleep(for: .milliseconds(500))
    XCTAssertFalse(
      transfers.since(back).contains(kCVImageBufferTransferFunction_sRGB as String),
      "system leaves SDR screens to OS tone mapping")

    await session.pause()
    await session.setSDRDisplayMapping(.fixedCurve)
    inputAssertEqual(await session.sdrDisplayMappingState, .active)
    XCTAssertEqual(
      transfers.displayedImmediately.last, kCVImageBufferTransferFunction_sRGB as String,
      "paused video shows its frame again mapped")
    await session.stop()
  }

  func testFailedMappingIsPublishedAndTheOSTakesOver() async throws {
    let fixture = MMTPlaybackTests.fixtureURL
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let backend = await FakeOutput()
    let transfers = Transfers()
    await OutputActor.run {
      backend.autoComplete = true
      backend.onVideoSample = { transfers.append($0) }
    }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend),
      limits: PlaybackLimits(maxSDRDisplayBytes: 1 << 20),
      workerFactory: { MediaWorker() })
    let token = session.captionDisplayRegistration.reserve()
    await session.updateCaptionDisplay(token: token, sequence: 1, geometry: nil, dynamicRange: .sdr)
    await session.setSDRDisplayMapping(.fixedCurve)
    _ = try await session.prepare(PlaybackSourceContext(.file(fixture)))
    let display = await backend.displayingAtClock()
    try await session.play()
    let clock = await backend.advancingClock()
    defer {
      clock.cancel()
      display.cancel()
    }
    let unmapped = try await wait(
      transfers, from: 0, for: kCVImageBufferTransferFunction_ITU_R_2100_HLG)
    XCTAssertTrue(unmapped, "the OS gets HLG when mapping cannot run")
    var state = await session.sdrDisplayMappingState
    for _ in 0..<100 where state != .unavailable(.resourceLimit) {
      try await Task.sleep(for: .milliseconds(20))
      state = await session.sdrDisplayMappingState
    }
    XCTAssertEqual(state, .unavailable(.resourceLimit))
    await session.setSDRDisplayMapping(.system)
    await session.setSDRDisplayMapping(.fixedCurve)
    let retried = await session.sdrDisplayMappingState
    XCTAssertEqual(retried, .active, "choosing again retries mapping")
    await session.stop()
  }

  func testDynamicRangeFollowsPotentialHeadroom() {
    XCTAssertEqual(DisplayDynamicRange(potentialHeadroom: 1), .sdr)
    XCTAssertEqual(DisplayDynamicRange(potentialHeadroom: 16), .hdr)
    XCTAssertEqual(DisplayDynamicRange(potentialHeadroom: 1.2), .hdr)
  }
}
