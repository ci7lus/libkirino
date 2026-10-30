// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import XCTest

@testable import KirinoPlayer

#if os(macOS)
  import AppKit
#endif

final class ImageSourceTests: XCTestCase, @unchecked Sendable {
  private func observation() throws -> ObservedVideo {
    let sample = try ImageSamples.video()
    let source = PlaybackSourceID(value: 7)
    let identity = PresentationIdentity(
      scope: PresentationScope(sourceID: source, generation: 1, epoch: 0), nativeEpoch: 0,
      sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
      trackID: PlaybackTrackID(sourceID: source, value: 1), pts: .invalid, duration: .invalid)
    return ObservedVideo(
      pixelBuffer: try XCTUnwrap(CMSampleBufferGetImageBuffer(sample)),
      sample: sample, identity: identity, output: .normal,
      stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10))
  }
  func testVideoOnlyDoesNotRequireCaptionReceipt() throws {
    let budget = PresentationBudget(maxOwners: 4, maxBytes: 1 << 20)
    let observed = try observation()
    let source = try ImageCapture.copy(observed, captions: nil, budget: budget)
    XCTAssertNil(source.captions)
    XCTAssertEqual(source.identity, observed.identity)
    XCTAssertFalse(source.pixelBuffer === observed.pixelBuffer)
    XCTAssertEqual(budget.usage.owners, 1)
  }
  func testCopiedBufferKeepsReservationAfterSourceRelease() throws {
    let budget = PresentationBudget(maxOwners: 1, maxBytes: 1 << 20)
    var source: DisplayImageSource? = try ImageCapture.copy(
      observation(), captions: nil, budget: budget)
    var retained: CVPixelBuffer? = source?.pixelBuffer
    source = nil
    XCTAssertEqual(budget.usage.owners, 1)
    XCTAssertThrowsError(try ImageCapture.copy(observation(), captions: nil, budget: budget))
    XCTAssertEqual(CVPixelBufferGetWidth(try XCTUnwrap(retained)), 64)
    retained = nil
    XCTAssertEqual(budget.usage.owners, 0)
    XCTAssertEqual(budget.usage.bytes, 0)
  }
  func testCaptureKeepsDisplayedAAndAppliedCaptionA() async throws {
    let result = try await CaptionInformationTests.result()
    let receipt = AppliedCaptionSnapshot(
      scope: result.key.scope, sequence: 42,
      results: [result], position: result.position)
    let source = try ImageCapture.copy(
      observation(), captions: receipt,
      budget: PresentationBudget(maxOwners: 4, maxBytes: 1 << 20))
    XCTAssertEqual(source.captions?.sequence, 42)
    XCTAssertEqual(source.captions?.caption.text, receipt.caption.text)
    XCTAssertTrue(source.captions?.caption.image === receipt.caption.image)
  }
  @MainActor func testMailboxSnapshotRejectsPendingVisibility() async throws {
    let mailbox = CaptionPresentationMailbox { _ in }
    let scope = CaptionScope(generation: 1, revision: 1)
    mailbox.update(scope)
    await Task.yield()
    let before = mailbox.captureSnapshot()
    XCTAssertFalse(before.isApplying)
    mailbox.setVisible(false)
    XCTAssertTrue(mailbox.captureSnapshot().isApplying)
    await Task.yield()
    XCTAssertFalse(mailbox.captureSnapshot().matches(before))
  }
  func testReservationAdjustmentAndFailuresRefundExactly() throws {
    let budget = PresentationBudget(maxOwners: 2, maxBytes: 100)
    var lease: PresentationLease? = try budget.reserve(bytes: 40)
    try lease?.adjust(to: 80)
    XCTAssertEqual(budget.usage.bytes, 80)
    XCTAssertThrowsError(try lease?.adjust(to: 101))
    XCTAssertEqual(budget.usage.bytes, 80)
    try lease?.adjust(to: 20)
    XCTAssertEqual(budget.usage.bytes, 20)
    lease = nil
    XCTAssertEqual(budget.usage.bytes, 0)
  }

  private func settledMailbox() async throws -> CaptionPresentationMailbox {
    let mailbox = CaptionPresentationMailbox { _ in }
    mailbox.update(CaptionScope(generation: 1, revision: 1))
    let deadline = ContinuousClock.now + .seconds(2)
    while mailbox.captureSnapshot().isApplying && ContinuousClock.now < deadline {
      await Task.yield()
    }
    XCTAssertNotNil(mailbox.captureSnapshot().receipt)
    return mailbox
  }
  func testApplyingCaptionRetriesAtMostTwice() async throws {
    let mailbox = try await settledMailbox()
    let observed = try observation()
    let counter = ImageObservationCounter()
    do {
      _ = try await ImageCapture.acquire(
        includeCaptions: true, mailbox: mailbox,
        budget: PresentationBudget()
      ) {
        let count = await counter.increment()
        mailbox.revise(CaptionScope(generation: 1, revision: UInt64(count + 1)))
        return observed
      }
      XCTFail("Changing caption revision must not produce a mixed pair")
    } catch {
      XCTAssertEqual(error as? ImageCaptureFailure, .unavailable(.captionApplying))
    }
    inputAssertEqual(await counter.count, 2)
  }
  func testHiddenAndAbsentAreFrozenDistinctly() async throws {
    for state in [CaptionDisplayState.hidden, .absent] {
      let result = try await CaptionInformationTests.result(state: state)
      let receipt = AppliedCaptionSnapshot(
        scope: result.key.scope, sequence: 42,
        results: [result], position: result.position)
      let source = try ImageCapture.copy(
        observation(), captions: receipt,
        budget: PresentationBudget())
      XCTAssertEqual(source.captions?.caption.state, state)
    }
  }
  func testFrozenCaptionChangeDoesNotMutateAcquiredSource() async throws {
    let mailbox = try await settledMailbox()
    let result = try await CaptionInformationTests.result()
    mailbox.presentPlanes([result], at: result.position, scope: result.key.scope, identity: nil)
    let deadline = ContinuousClock.now + .seconds(2)
    while mailbox.captureSnapshot().isApplying && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let observed = try observation()
    let source = try await ImageCapture.acquire(
      includeCaptions: true, mailbox: mailbox,
      budget: PresentationBudget()
    ) { observed }
    let sequence = source.captions?.sequence
    mailbox.setVisible(false)
    while mailbox.captureSnapshot().isApplying && ContinuousClock.now < deadline {
      await Task.yield()
    }
    XCTAssertEqual(source.captions?.sequence, sequence)
    XCTAssertEqual(source.captions?.caption.state, .available)
    XCTAssertEqual(mailbox.appliedCaption?.caption.state, .hidden)
  }

  func testSeekReconnectAndStopInvalidateInFlightAcquisition() async throws {
    let mailbox = try await settledMailbox()
    let observed = try observation()
    let budget = PresentationBudget()
    do {
      _ = try await ImageCapture.acquire(
        includeCaptions: false, mailbox: mailbox,
        budget: budget, isCurrent: { false }, observe: { observed }
      )
      XCTFail("Invalidated operation must not deliver an old image")
    } catch {
      XCTAssertEqual(error as? ImageCaptureFailure, .stale)
    }
    XCTAssertEqual(budget.usage.bytes, 0)
    XCTAssertEqual(budget.usage.owners, 0)
  }

  #if os(macOS)
    @MainActor func testCaptureSurvivesHistoryWorkerAndSessionDestruction() async throws {
      let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
      var session: PlaybackSession? = await PlaybackSession()
      _ = try await session!.prepare(
        PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))))
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 240),
        styleMask: [.titled], backing: .buffered, defer: false)
      window.isReleasedWhenClosed = false
      window.contentView?.wantsLayer = true
      let layer = try XCTUnwrap(session!.displayLayer)
      layer.frame = window.contentView!.bounds
      window.contentView?.layer?.addSublayer(layer)
      window.level = .floating
      window.center()
      window.orderFrontRegardless()
      defer { window.orderOut(nil) }
      try await session!.play()
      let deadline = ContinuousClock.now + .seconds(3)
      var last = await session!.observation()
      while ContinuousClock.now < deadline {
        last = await session!.observation()
        if last.displayedSampleID != nil { break }
        try await Task.sleep(for: .milliseconds(20))
      }
      if last.displayedSampleID == nil {
        let directory = root.appendingPathComponent(".local/reports")
        try FileManager.default.createDirectory(
          at: directory, withIntermediateDirectories: true)
        let evidence = ImageSourceDisplayEvidence(
          visible: window.isVisible,
          occluded: !window.occlusionState.contains(.visible),
          screenAvailable: window.screen != nil,
          observation: last)
        try JSONEncoder().encode(evidence).write(
          to: directory.appendingPathComponent("image-source-display-failure.json"))
      }
      let source = try await session!.acquireImageSource(
        output: .normal, includeCaptions: false)
      await session!.stop()
      session = nil
      XCTAssertEqual(CVPixelBufferGetWidth(source.pixelBuffer), 320)
      XCTAssertTrue(CMSampleBufferIsValid(source.sample))
      XCTAssertNotNil(source.identity.sampleID)
    }
  #endif
}

#if os(macOS)
  private struct ImageSourceDisplayEvidence: Encodable {
    let visible, occluded, screenAvailable: Bool
    let observation: PlaybackObservation
  }
#endif

private actor ImageObservationCounter {
  private(set) var count = 0
  func increment() -> Int {
    count += 1
    return count
  }
}
