// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

#if os(macOS)
  import AppKit
#endif

final class FrozenPresentationTests: XCTestCase, @unchecked Sendable {
  @MainActor func testCoverCanBecomeReadyAfterOneSecond() async throws {
    let readiness = LateCoverReadiness()
    let mailbox = CaptionPresentationMailbox(
      apply: { _ in }, coverIsReady: { readiness.ready })
    let scope = CaptionScope(generation: 1, revision: 1)
    mailbox.update(scope)
    defer { mailbox.update(CaptionScope(generation: 2, revision: 0)) }
    mailbox.holdFrozen(
      FrozenCoverFrame(sample: try SyntheticSamples.video()), scope: scope)
    try await Task.sleep(for: .milliseconds(1150))
    XCTAssertFalse(mailbox.isCoverReady)
    readiness.ready = true
    let deadline = ContinuousClock.now + .milliseconds(500)
    while !mailbox.isCoverReady && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    XCTAssertTrue(mailbox.isCoverReady)
  }
  private let scope = PresentationScope(
    sourceID: PlaybackSourceID(value: 7), generation: 2, epoch: 3)
  private let captionScope = CaptionScope(generation: 2, revision: 4)

  func testFreezesDisplayedAInsteadOfQueuedB() async throws {
    let a = try Self.frame(value: 40, pts: 1)
    let b = try Self.frame(value: 180, pts: 2)
    let (output, backend) = await Self.output(displaying: a)
    let mailbox = await captions()
    let queued = await output.enqueueVideo(b.sample, output: .normal, epoch: 0)
    XCTAssertEqual(queued, .accepted)
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [a, b], captions: mailbox, captionScope: captionScope,
      maxBytes: 1 << 20)
    guard case .available(let frozen) = result else { return XCTFail("no frozen display") }
    XCTAssertEqual(frozen.identity.pts.value, 1)
    XCTAssertEqual(frozen.identity.scope, scope)
    XCTAssertEqual(Self.luma(frozen.sample), 40)
    XCTAssertNotEqual(Self.surface(frozen.sample), Self.surface(a.sample))
    let pending = await OutputActor.run { backend.pendingVideoCount }
    XCTAssertEqual(pending, 0)
    XCTAssertLessThanOrEqual(frozen.bytes, 1 << 20)
  }

  func testAppliedCaptionMatchesFrozenVideo() async throws {
    let frame = try Self.frame(value: 40, pts: 1)
    let (output, _) = await Self.output(displaying: frame)
    let mailbox = await captions()
    let image = try Self.caption()
    let time = PlaybackTime(value: 1, timescale: 1, epoch: 3)
    mailbox.present(image, at: time, scope: captionScope)
    await waitUntil { mailbox.appliedCaption?.image === image }
    let before = mailbox.appliedCaption
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [frame], captions: mailbox, captionScope: captionScope,
      maxBytes: 1 << 20)
    guard case .available(let frozen) = result else { return XCTFail("no frozen caption") }
    XCTAssertTrue(frozen.caption.image === image)
    XCTAssertEqual(frozen.caption.sequence, before?.sequence)
    XCTAssertEqual(frozen.caption.position, time)
    mailbox.present(nil, at: time, scope: captionScope)
    await Task.yield()
    XCTAssertTrue(
      mailbox.appliedCaption?.image === image, "sealed caption accepted later timeline work")
    mailbox.setVisible(false)
    await waitUntil { !mailbox.captureSnapshot().isApplying }
    XCTAssertNil(mailbox.appliedCaption?.image)
    XCTAssertEqual(mailbox.appliedCaption?.caption.state, .hidden)
    XCTAssertEqual(mailbox.appliedCaption?.superimpose.state, .hidden)
    XCTAssertTrue(frozen.caption.image === image, "hiding discarded the frozen caption")
  }

  func testNoVideoBeforeFirstDisplayOrAudioOnly() async throws {
    let frame = try Self.frame(value: 40, pts: 1)
    let (output, _) = await Self.output(displaying: nil)
    let mailbox = await captions()
    for candidates in [[], [frame]] {
      let result = await output.freezeDisplayed(
        scope: scope, candidates: candidates, captions: mailbox, captionScope: captionScope,
        maxBytes: 1 << 20)
      guard case .unavailable(.noDisplayedVideo) = result else {
        return XCTFail("invented a displayed frame")
      }
    }
  }

  func testUnknownSurfaceIsUnavailable() async throws {
    let a = try Self.frame(value: 40, pts: 1)
    let b = try Self.frame(value: 180, pts: 2)
    let (output, _) = await Self.output(displaying: b)
    let mailbox = await captions()
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [a], captions: mailbox, captionScope: captionScope,
      maxBytes: 1 << 20)
    guard case .unavailable(.unknownSurface) = result else {
      return XCTFail("guessed the last enqueued sample")
    }
  }

  func testFrozenCopyReleasesDecoderPool() async throws {
    let mailbox = await captions()
    weak var lease: NSObject?
    var frame: OwnedMedia? = try Self.frame(value: 53, pts: 1)
    autoreleasepool {
      let sentinel = NSObject()
      lease = sentinel
      CVBufferSetAttachment(
        CMSampleBufferGetImageBuffer(frame!.sample)!,
        "org.libkirino.apple.native-frame" as CFString, sentinel, .shouldNotPropagate)
    }
    let (output, _) = await Self.output(displaying: frame)
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [frame!], captions: mailbox, captionScope: captionScope,
      maxBytes: 1 << 20)
    frame = nil
    guard case .available(let frozen) = result else { return XCTFail("no frozen copy") }
    XCTAssertNil(lease, "the frozen copy retained the decoder frame lease")
    XCTAssertEqual(Self.luma(frozen.sample), 53)
    XCTAssertNil(
      CVBufferCopyAttachment(
        CMSampleBufferGetImageBuffer(frozen.sample)!,
        "org.libkirino.apple.native-frame" as CFString, nil))
  }

  func testCopyLimitDoesNotDiscardDisplayedImage() async throws {
    let frame = try Self.frame(value: 40, pts: 1)
    let (output, backend) = await Self.output(displaying: frame)
    let mailbox = await captions()
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [frame], captions: mailbox, captionScope: captionScope,
      maxBytes: 1)
    guard case .unavailable(.limit) = result else {
      return XCTFail("copy exceeded its reservation")
    }
    let surface = await OutputActor.run {
      backend.observePresentation(output: .normal).surfaceID
    }
    XCTAssertEqual(surface, Self.surface(frame.sample))
  }

  func testUnconfirmedReplacementCannotFreezeDisplayedImage() async throws {
    let frame = try Self.frame(value: 40, pts: 1)
    let unrelated = try Self.frame(value: 180, pts: 2)
    let unrelatedSurface = try XCTUnwrap(Self.surface(unrelated.sample))
    for replacement in [DisplayReplacementResult.retained(surfaceID: unrelatedSurface), .failed] {
      let (output, backend) = await Self.output(displaying: frame)
      await OutputActor.run { backend.replacementResult = replacement }
      let mailbox = await captions()
      let result = await output.freezeDisplayed(
        scope: scope, candidates: [frame], captions: mailbox,
        captionScope: captionScope, maxBytes: 1 << 20)
      guard case .unavailable(.rendererFailed) = result else {
        return XCTFail("unconfirmed replacement became a frozen presentation")
      }
      let frozen = await output.frozenVideo
      XCTAssertNil(frozen)
    }
  }

  func testCopyPreservesYUVFormatsAndColourMetadata() async throws {
    for format in [
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
      kCVPixelFormatType_420YpCbCr10BiPlanarFullRange,
    ] {
      let frame = try Self.frame(value: 53, pts: 1, format: format)
      let (output, _) = await Self.output(displaying: frame)
      let mailbox = await captions()
      let result = await output.freezeDisplayed(
        scope: scope, candidates: [frame], captions: mailbox,
        captionScope: captionScope, maxBytes: 1 << 20)
      guard case .available(let frozen) = result else {
        return XCTFail("YUV format refused: \(format)")
      }
      let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(frozen.sample))
      XCTAssertEqual(CVPixelBufferGetPixelFormatType(pixel), format)
      XCTAssertEqual(Self.luma(frozen.sample), 53)
      XCTAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil) as? String,
        kCVImageBufferYCbCrMatrix_ITU_R_709_2 as String)
    }
  }

  func testCaptionApplyInFlightCannotBeReportedAsApplied() async throws {
    let entered = DispatchSemaphore(value: 0)
    let release = DispatchSemaphore(value: 0)
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { command in
      if case .present = command {
        entered.signal()
        _ = release.wait(timeout: .now() + 2)
      }
      command.apply(to: overlay)
    }
    mailbox.update(captionScope)
    await waitUntil { mailbox.appliedCaption != nil }
    let image = try Self.caption()
    mailbox.present(image, at: PlaybackTime(value: 1, timescale: 1), scope: captionScope)
    let applying = await withCheckedContinuation { result in
      DispatchQueue.global().async {
        result.resume(returning: entered.wait(timeout: .now() + 1) == .success)
      }
    }
    XCTAssertTrue(applying)
    let requested = CaptionScope(
      generation: captionScope.generation, revision: captionScope.revision + 1)
    mailbox.update(requested)
    let frame = try Self.frame(value: 40, pts: 1)
    let (output, _) = await Self.output(displaying: frame)
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [frame], captions: mailbox,
      captionScope: requested, maxBytes: 1 << 20)
    if case .unavailable(.captionApplying) = result {
    } else {
      XCTFail("an unfinished application was labelled applied")
    }
    release.signal()
    await waitUntil { !mailbox.captionIsApplying }
    let completed = await output.frozenPresentation()
    guard case .available(let frozen) = completed else {
      return XCTFail("settled caption was unavailable")
    }
    XCTAssertNil(frozen.caption.image, "obsolete in-flight image must not become frozen state")
    let actuallyApplied = await overlay.image
    XCTAssertNil(actuallyApplied)
  }

  func testStopSerializesPhysicalReplacementAndRejectsItsLateResult() async throws {
    let a = try Self.frame(value: 40, pts: 1)
    let (output, backend) = await Self.output(displaying: a)
    let mailbox = await captions()
    await OutputActor.run {
      backend.holdReplacement = true
      backend.autoComplete = true
    }
    let freezing = Task {
      await output.freezeDisplayed(
        scope: scope, candidates: [a], captions: mailbox,
        captionScope: captionScope, maxBytes: 1 << 20)
    }
    let deadline = ContinuousClock.now + .seconds(1)
    while !(await backend.replacing) && ContinuousClock.now < deadline { await Task.yield() }
    let stopping = Task { await output.flush(at: .zero, epoch: 99) }
    try await Task.sleep(for: .milliseconds(10))
    let count = await backend.physicalFlushCount
    XCTAssertEqual(count, 0, "stop overlapped the renderer replacement")
    await backend.completeReplacement()
    inputAssertTrue(await stopping.value)
    guard case .unavailable(.rendererFailed) = await freezing.value else {
      return XCTFail("late freeze completion survived stop")
    }
    guard case .unavailable(.noDisplayedVideo) = await output.frozenPresentation() else {
      return XCTFail("late freeze restored its owner")
    }
  }

  func testPendingRevisionClearPreservesTheActuallyAppliedCaption() async throws {
    let overlay = CaptionOverlay()
    let mailbox = CaptionPresentationMailbox { $0.apply(to: overlay) }
    mailbox.update(captionScope)
    let image = try Self.caption()
    mailbox.present(image, at: PlaybackTime(value: 1, timescale: 1), scope: captionScope)
    await waitUntil { mailbox.appliedCaption?.image === image }
    let entered = DispatchSemaphore(value: 0)
    let release = DispatchSemaphore(value: 0)
    let held = Task { @MainActor in Self.holdUI(entered: entered, release: release) }
    let started = await withCheckedContinuation { result in
      DispatchQueue.global().async {
        result.resume(returning: entered.wait(timeout: .now() + 1) == .success)
      }
    }
    XCTAssertTrue(started)
    let requested = CaptionScope(
      generation: captionScope.generation, revision: captionScope.revision + 1)
    mailbox.update(requested)
    let a = try Self.frame(value: 40, pts: 1)
    let (output, _) = await Self.output(displaying: a)
    let result = await output.freezeDisplayed(
      scope: scope, candidates: [a], captions: mailbox,
      captionScope: requested, maxBytes: 1 << 20)
    release.signal()
    await held.value
    guard case .available(let frozen) = result else {
      return XCTFail("pending clear hid the applied caption receipt")
    }
    XCTAssertTrue(frozen.caption.image === image)
    XCTAssertEqual(frozen.caption.scope, captionScope)
    let stillApplied = await overlay.image
    XCTAssertTrue(stillApplied === image)
  }

  #if os(macOS)
    @MainActor func testHiddenRendererKeepsFrozenPresentation() async throws {
      let surface = VideoSurface()
      let window = NSWindow(
        contentRect: NSRect(x: 100, y: 100, width: 320, height: 240),
        styleMask: [.titled], backing: .buffered, defer: false)
      window.level = .floating
      window.contentView!.wantsLayer = true
      window.contentView!.layer!.addSublayer(surface.layer)
      surface.layer.frame = window.contentView!.bounds
      defer { window.orderOut(nil) }
      window.orderFrontRegardless()

      let frame = try Self.frame(value: 53, pts: 1)
      let original = try XCTUnwrap(Self.surface(frame.sample))
      let output = await AppleOutput(video: surface.renderer)
      inputAssertTrue(await output.flush(at: .zero, epoch: 3))
      inputAssertEqual(
        await output.enqueueVideo(frame.sample, output: .normal, epoch: 3), .accepted)
      await output.setRate(1, at: CMTime(value: 1, timescale: 1))
      var observed = await output.observePresentation(output: .normal)
      let displayDeadline = ContinuousClock.now + .seconds(2)
      while observed.surfaceID != original, ContinuousClock.now < displayDeadline {
        try await Task.sleep(for: .milliseconds(10))
        observed = await output.observePresentation(output: .normal)
      }
      XCTAssertEqual(observed.surfaceID, original)
      await output.setRate(0, at: .invalid)
      window.orderOut(nil)
      let occlusionDeadline = ContinuousClock.now + .seconds(2)
      while window.occlusionState.contains(.visible), ContinuousClock.now < occlusionDeadline {
        try await Task.sleep(for: .milliseconds(10))
      }
      XCTAssertFalse(window.occlusionState.contains(.visible))
      try await Task.sleep(for: .seconds(2))

      let mailbox = await captions()
      let result = await output.freezeDisplayed(
        scope: scope, candidates: [frame], captions: mailbox,
        captionScope: captionScope, maxBytes: 1 << 20)
      guard case .available(let frozen) = result else {
        return XCTFail("occlusion discarded the displayed frame: \(result)")
      }
      XCTAssertEqual(frozen.identity.pts.value, 1)
      XCTAssertEqual(Self.luma(frozen.sample), 53)
      let copied = try XCTUnwrap(Self.surface(frozen.sample))
      XCTAssertNotEqual(copied, original)
      window.orderFrontRegardless()
      let replacementDeadline = ContinuousClock.now + .seconds(2)
      repeat {
        observed = await output.observePresentation(output: .normal)
        if observed.surfaceID == copied { break }
        try await Task.sleep(for: .milliseconds(10))
      } while ContinuousClock.now < replacementDeadline
      XCTAssertEqual(observed.surfaceID, copied)
    }

    @MainActor func testVisibleRendererPreservesAAndReleasesItsOriginalSurface() async throws {
      let surface = VideoSurface()
      let window = NSWindow(
        contentRect: NSRect(x: 100, y: 100, width: 320, height: 240),
        styleMask: [.titled], backing: .buffered, defer: false)
      window.contentView!.wantsLayer = true
      window.contentView!.layer!.addSublayer(surface.layer)
      surface.layer.frame = window.contentView!.bounds
      window.orderFrontRegardless()
      defer { window.orderOut(nil) }
      XCTAssertTrue(window.isVisible)
      let output = await AppleOutput(video: surface.renderer)
      let flushed = await output.flush(at: .zero, epoch: 3)
      XCTAssertTrue(flushed)
      weak var lease: NSObject?
      var a: OwnedMedia? = try await Self.hardwareFrame()
      let anchor = CMSampleBufferGetPresentationTimeStamp(a!.sample)
      let expectedLuma = Self.luma(a!.sample)
      autoreleasepool {
        // The bridge retains the decoder frame through the backing
        // owner installed as the wrapped pixel buffer's allocator context.
        var context = CFAllocatorContext()
        CFAllocatorGetContext(
          CFGetAllocator(CMSampleBufferGetImageBuffer(a!.sample)!), &context)
        lease = context.info.map {
          Unmanaged<NSObject>.fromOpaque($0).takeUnretainedValue()
        }
      }
      XCTAssertNotNil(lease, "the hardware sample had no native decoder lease")
      let original = Self.surface(a!.sample)
      let enqueued = await output.enqueueVideo(a!.sample, output: .normal, epoch: 3)
      XCTAssertEqual(enqueued, .accepted)
      await output.setRate(1, at: anchor)
      try await Task.sleep(for: .milliseconds(100))
      await output.setRate(0, at: .invalid)
      var observed = await output.observePresentation(output: .normal)
      for _ in 0..<200 where observed.surfaceID != original {
        try await Task.sleep(for: .milliseconds(10))
        observed = await output.observePresentation(output: .normal)
      }
      if observed.surfaceID != original {
        print(
          "visible-freeze: visible=\(window.isVisible) occluded=\(!window.occlusionState.contains(.visible))"
        )
        let handle = surface.renderer
        let rendererState = await OutputActor.run {
          let renderer = handle.renderer
          return
            "status=\(renderer.status.rawValue) error=\(String(describing: renderer.error)) ready=\(renderer.isReadyForMoreMediaData)"
        }
        print("visible-freeze: \(rendererState) rate=\(observed.rate)")
        print(
          "visible-freeze: clock=\(observed.clock.seconds) original=\(original) observed=\(String(describing: observed.surfaceID))"
        )
      }
      XCTAssertEqual(observed.surfaceID, original, "the real renderer never displayed A")
      let b = try Self.frame(value: 180, pts: 10)
      let queued = await output.enqueueVideo(b.sample, output: .normal, epoch: 3)
      XCTAssertEqual(queued, .accepted)
      let overlay = CaptionOverlay()
      let mailbox = CaptionPresentationMailbox(
        apply: { $0.apply(to: overlay, surface: surface) },
        coverIsReady: { surface.coverIsReady })
      mailbox.update(captionScope)
      let caption = try Self.caption()
      mailbox.present(caption, at: PlaybackTime(value: 0, timescale: 1), scope: captionScope)
      await waitUntil { mailbox.appliedCaption?.image === caption }
      let result = await output.freezeDisplayed(
        scope: scope, candidates: [a!, b], captions: mailbox,
        captionScope: captionScope, maxBytes: 1 << 20)
      a = nil
      guard case .available(let frozen) = result else {
        return XCTFail("real renderer freeze unavailable: \(result)")
      }
      let copied = Self.surface(frozen.sample)
      XCTAssertNotEqual(copied, original)
      for _ in 0..<100 where lease != nil { try await Task.sleep(for: .milliseconds(10)) }
      XCTAssertNil(lease, "the real renderer retained its old decoder-pool surface")
      var heldObservations = 0
      for _ in 0..<10 {
        try await Task.sleep(for: .milliseconds(20))
        let held = await output.observePresentation(output: .normal)
        XCTAssertEqual(held.surfaceID, copied)
        if held.surfaceID == copied { heldObservations += 1 }
      }
      XCTAssertTrue(frozen.caption.image === caption)
      XCTAssertEqual(Self.luma(frozen.sample), expectedLuma)
      await OutputActor.run { output.backend.setRate(1, at: CMTime(value: 11, timescale: 1)) }
      try await Task.sleep(for: .milliseconds(100))
      await output.setRate(0, at: .invalid)
      let afterQueuedTime = await output.observePresentation(output: .normal)
      XCTAssertEqual(afterQueuedTime.surfaceID, copied, "pending B survived the freeze flush")
      mailbox.holdFrozen(FrozenCoverFrame(sample: frozen.sample), scope: captionScope)
      let coverDeadline = ContinuousClock.now + .seconds(1)
      while !mailbox.isCoverReady && ContinuousClock.now < coverDeadline {
        try await Task.sleep(for: .milliseconds(2))
      }
      XCTAssertTrue(mailbox.isCoverReady, "the YUV cover was never presented")
      let next = try Self.frame(value: 180, pts: 20)
      await OutputActor.run {
        _ = output.backend.enqueueVideo(next.sample, output: .normal)
        output.backend.setRate(1, at: CMTime(value: 20, timescale: 1))
      }
      try await Task.sleep(for: .milliseconds(100))
      await output.setRate(0, at: .invalid)
      let nextDisplay = await output.observePresentation(output: .normal)
      XCTAssertEqual(nextDisplay.surfaceID, Self.surface(next.sample))
      XCTAssertTrue(surface.coverIsReady, "new video escaped the frozen cover")
      XCTAssertTrue(
        overlay.image === caption, "old caption was released before visual handoff")
      let nextScope = CaptionScope(generation: 3, revision: 1)
      mailbox.transition(to: nextScope)
      await waitUntil { mailbox.transitionCompleted(generation: nextScope.generation) }
      XCTAssertFalse(surface.coverIsReady)
      XCTAssertNil(overlay.image)
      XCTAssertEqual(overlay.generation, nextScope.generation)
      if let report = ProcessInfo.processInfo.environment["KIRINO_FREEZE_REPORT"] {
        let values: [String: Any] = [
          "visibleWindow": window.isVisible,
          "displayedPTS": frozen.identity.pts.value, "originalSurface": original!,
          "frozenSurface": copied!, "luma": Self.luma(frozen.sample)!,
          "pixelFormat": CVPixelBufferGetPixelFormatType(
            CMSampleBufferGetImageBuffer(frozen.sample)!),
          "bytes": frozen.bytes, "originalLeaseReleased": lease == nil,
          "decoderPath": "requiredHardware",
          "captionAppliedSequence": frozen.caption.sequence,
          "heldObservations": heldObservations,
          "pendingDiscardVerified": afterQueuedTime.surfaceID == copied,
        ]
        try JSONSerialization.data(
          withJSONObject: values, options: [.prettyPrinted, .sortedKeys]
        )
        .write(to: URL(fileURLWithPath: report))
      }
    }
  #endif

  private static func hardwareFrame() async throws -> OwnedMedia {
    let decoded = try await FrameBridgeTests.frame(
      "avc-stereo", kind: KIRINO_MEDIA_VIDEO, hardware: true)
    let view = kirino_frame_view(decoded.pointer)!.pointee
    let converter = try VideoFrameConverter()
    let image = try converter.copy(decoded.pointer)
    CVBufferSetAttachment(
      image, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: 2)] as CFDictionary, .shouldPropagate)
    var description: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: image,
        formatDescriptionOut: &description), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: view.pts.value, timescale: view.pts.timescale),
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: image,
        formatDescription: description!, sampleTiming: &timing, sampleBufferOut: &sample),
      noErr)
    return OwnedMedia(
      sample: try XCTUnwrap(sample), kind: .video, trackID: .fixture(11),
      nativeEpoch: view.epoch, formatID: 1, bytes: CVPixelBufferGetDataSize(image))
  }

  private func captions() async -> CaptionPresentationMailbox {
    let mailbox = CaptionPresentationMailbox { _ in }
    mailbox.update(captionScope)
    await waitUntil { mailbox.appliedCaption?.scope == self.captionScope }
    return mailbox
  }
  @MainActor private static func holdUI(entered: DispatchSemaphore, release: DispatchSemaphore) {
    entered.signal()
    _ = release.wait(timeout: .now() + 2)
  }

  private func waitUntil(_ condition: @Sendable () -> Bool) async {
    let deadline = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < deadline {
      if condition() { return }
      try? await Task.sleep(for: .milliseconds(1))
    }
    XCTFail("caption application did not complete")
  }

  @OutputActor private static func output(displaying frame: OwnedMedia?) -> (
    AppleOutput, FakeOutput
  ) {
    let backend = FakeOutput()
    backend.displayedSample = frame?.sample
    return (AppleOutput(backend: backend), backend)
  }

  static func frame(
    value: UInt8, pts: Int64,
    format: OSType = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
  ) throws -> OwnedMedia {
    var pixel: CVPixelBuffer?
    let attrs = [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary
    XCTAssertEqual(
      CVPixelBufferCreate(
        nil, 64, 48,
        format, attrs, &pixel), kCVReturnSuccess)
    let image = try XCTUnwrap(pixel)
    CVPixelBufferLockBaseAddress(image, [])
    for plane in 0..<CVPixelBufferGetPlaneCount(image) {
      memset(
        CVPixelBufferGetBaseAddressOfPlane(image, plane), plane == 0 ? Int32(value) : 128,
        CVPixelBufferGetBytesPerRowOfPlane(image, plane)
          * CVPixelBufferGetHeightOfPlane(image, plane))
    }
    CVPixelBufferUnlockBaseAddress(image, [])
    CVBufferSetAttachment(
      image, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: 2)] as CFDictionary, .shouldPropagate)
    CVBufferSetAttachment(
      image, kCVImageBufferYCbCrMatrixKey,
      kCVImageBufferYCbCrMatrix_ITU_R_709_2, .shouldPropagate)
    var description: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil,
        imageBuffer: image, formatDescriptionOut: &description), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: pts, timescale: 1), decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: image,
        formatDescription: description!, sampleTiming: &timing, sampleBufferOut: &sample),
      noErr)
    return OwnedMedia(
      sample: try XCTUnwrap(sample), kind: .video, trackID: .fixture(11),
      nativeEpoch: 9, formatID: 1, bytes: CVPixelBufferGetDataSize(image))
  }

  static func surface(_ sample: CMSampleBuffer) -> UInt32? {
    CMSampleBufferGetImageBuffer(sample).flatMap {
      CVPixelBufferGetIOSurface($0)?.takeUnretainedValue()
    }
    .map { IOSurfaceGetID($0) }
  }

  static func luma(_ sample: CMSampleBuffer) -> UInt8? {
    guard let pixel = CMSampleBufferGetImageBuffer(sample) else { return nil }
    CVPixelBufferLockBaseAddress(pixel, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
    return CVPixelBufferGetBaseAddressOfPlane(pixel, 0)?.load(as: UInt8.self)
  }

  private static func caption() throws -> CaptionImage {
    var config = KirinoCaptionConfig()
    config.format = KIRINO_CAPTION_FORMAT_B24
    config.profile = KIRINO_CAPTION_PROFILE_A
    var native: OpaquePointer?
    XCTAssertEqual(kirino_caption_create(&config, &native), KIRINO_OK)
    let captions = try XCTUnwrap(native)
    defer { kirino_caption_destroy(captions) }
    var image: OpaquePointer?
    let time = KirinoTime(value: 1, timescale: 1, epoch: 0, valid: true)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_caption_select(captions, nil, time, &snapshot), KIRINO_OK)
    let selected = try XCTUnwrap(snapshot)
    defer { kirino_caption_snapshot_release(selected) }
    var renderer: OpaquePointer?
    XCTAssertEqual(kirino_caption_renderer_create(nil, &renderer), KIRINO_OK)
    let raster = try XCTUnwrap(renderer)
    defer { kirino_caption_renderer_destroy(raster) }
    var request = KirinoCaptionRenderRequest()
    request.width = 960
    request.height = 540
    XCTAssertEqual(
      kirino_caption_snapshot_render(raster, selected, &request, &image), KIRINO_OK)
    return CaptionImage(adopting: try XCTUnwrap(image))
  }
}

@MainActor final class LateCoverReadiness {
  var ready = false
}
