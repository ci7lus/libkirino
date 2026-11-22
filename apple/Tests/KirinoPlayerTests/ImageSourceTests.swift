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
  func testCaptureMatchesCaptionIntervalInTheVideoNativeEpoch() async throws {
    let result = try await CaptionInformationTests.result(at: .init(value: 1500, timescale: 1000))
    let pendingSuperimpose = CaptionRenderResult(
      key: .init(
        source: result.key.source, observation: result.key.observation, scope: result.key.scope,
        epoch: result.key.epoch, component: .init(sourceID: result.key.source, value: 2),
        plane: .superimpose, output: .normal, selectionRevision: 1, renderRevision: 1,
        fontRevision: 0, documentSerial: 0, visible: true, documentState: .pending),
      document: nil, image: nil, position: result.position, state: .pending, failure: nil)
    let document = try XCTUnwrap(result.document)
    XCTAssertNotNil(result.image)
    XCTAssertTrue(document.end.valid)
    let native = document.nativeEpoch
    let laterFrame = CMTime(value: 1600, timescale: 1000)
    let cases = [
      (nativeEpoch: native, presentationEpoch: native + 1, pts: laterFrame, matches: true),
      (nativeEpoch: native + 1, presentationEpoch: native, pts: laterFrame, matches: false),
      (
        nativeEpoch: native, presentationEpoch: native + 1, pts: document.end.cmTime, matches: false
      ),
    ]
    for frame in cases {
      let sample = try SyntheticSamples.video(at: frame.pts)
      let scope = PresentationScope(
        sourceID: document.source, generation: result.key.scope.generation,
        epoch: frame.presentationEpoch)
      let identity = PresentationIdentity(
        scope: scope, nativeEpoch: frame.nativeEpoch,
        sampleID: VideoSampleIdentity(serial: 2, decodedFrameSerial: 2, outputIndex: 0),
        trackID: PlaybackTrackID(sourceID: document.source, value: 1),
        pts: PlaybackTime(frame.pts, epoch: scope.epoch),
        duration: PlaybackTime(CMSampleBufferGetDuration(sample), epoch: scope.epoch))
      let video = ObservedVideo(
        pixelBuffer: try XCTUnwrap(CMSampleBufferGetImageBuffer(sample)), sample: sample,
        identity: identity, output: .normal,
        stamp: VideoObservationStamp(revision: 2, uptimeNanoseconds: 20))
      let candidate = ImageCaptureCandidate(video: video)
      for results in [[result], [result, pendingSuperimpose]] {
        let receipt = AppliedCaptionSnapshot(
          scope: result.key.scope, sequence: 1, results: results,
          position: PlaybackTime(result.position.cmTime, epoch: scope.epoch))
        let withoutComponents: Set<CaptionPlane> = results.count == 1 ? [.superimpose] : []
        XCTAssertEqual(
          candidate.canUseInlineCaption(
            receipt, at: frame.pts, withoutComponents: withoutComponents),
          frame.matches,
          "native epoch \(frame.nativeEpoch), PTS \(frame.pts), planes \(results.count)")
      }
    }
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
    let snapshot = mailbox.captureSnapshot()
    var candidate = ImageCaptureCandidate(video: try observation())
    candidate.useCaption(try XCTUnwrap(snapshot.receipt), stamp: snapshot.stamp)
    let source = try await candidate.copy(budget: PresentationBudget())
    let sequence = source.captions?.sequence
    mailbox.setVisible(false)
    while mailbox.captureSnapshot().isApplying && ContinuousClock.now < deadline {
      await Task.yield()
    }
    XCTAssertEqual(source.captions?.sequence, sequence)
    XCTAssertEqual(source.captions?.caption.state, .available)
    XCTAssertEqual(mailbox.appliedCaption?.caption.state, .hidden)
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
      let source = try await session!.acquireImageSource(includeCaptions: false)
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
