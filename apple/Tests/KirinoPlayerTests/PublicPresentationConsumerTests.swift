// SPDX-License-Identifier: MPL-2.0
import Foundation
import ImageIO
import KirinoPlayer
import XCTest

#if os(macOS)
  import AppKit
#endif

final class PublicPresentationConsumerTests: XCTestCase, @unchecked Sendable {
  func testPublicImageRequestsFailuresAndCaptionSequence() async throws {
    let session = await PlaybackSession()
    await session.stop()
    let before = await session.captionInformation()
    do {
      _ = try await session.captureImage(ImageCaptureRequest(sdrVideo: .jpeg(quality: .nan)))
      XCTFail("Invalid JPEG quality accepted")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .invalidRequest) }
    for output in [CaptionOutputID.normal, .pictureInPicture] {
      do {
        _ = try await session.captureImage(
          ImageCaptureRequest(output: output, includeCaptions: false, sdrVideo: .png))
        XCTFail("Stopped output returned an image")
      } catch ImageCaptureFailure.unavailable {}
    }
    let after = await session.captionInformation()
    XCTAssertEqual(after.sequence, before.sequence)
    let usage = await session.presentationResourceUsage()
    XCTAssertEqual(usage.imageJobs, 0)
    XCTAssertEqual(usage.imageOwners, 0)
    await session.setAudioSpatializationPolicy(.disabled)
  }

  #if os(macOS)
    @MainActor func testPublicVisibleImageSurvivesStopWithoutChangingCaptionReceipt()
      async throws
    {
      let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
      let session = await PlaybackSession()
      _ = try await session.prepare(
        PlaybackSourceContext(
          .file(root.appendingPathComponent(".local/fixtures/group3-images.ts"))))
      let window = NSWindow(
        contentRect: CGRect(x: 0, y: 0, width: 320, height: 240),
        styleMask: [.titled], backing: .buffered, defer: false)
      window.isReleasedWhenClosed = false
      window.contentView?.wantsLayer = true
      let layer = try XCTUnwrap(session.displayLayer)
      layer.frame = window.contentView!.bounds
      window.contentView?.layer?.addSublayer(layer)
      window.center()
      window.orderFrontRegardless()
      defer { window.orderOut(nil) }
      await session.setMuted(true)
      try await session.play()
      let deadline = ContinuousClock.now + .seconds(3)
      while await session.observation().displayedSampleID == nil,
        ContinuousClock.now < deadline
      {
        try await Task.sleep(for: .milliseconds(20))
      }
      await session.pause()
      let before = await session.captionInformation()
      let image = try await session.captureImage(
        ImageCaptureRequest(
          includeCaptions: false, sdrVideo: .png, hlgVideo: .sdr(.heif(quality: 0.9))))
      let after = await session.captionInformation()
      XCTAssertEqual(after.sequence, before.sequence)
      XCTAssertNotNil(image.metadata.identity.sampleID)
      XCTAssertEqual(image.metadata.output, .normal)
      XCTAssertEqual(image.metadata.outputColor, .sRGB)
      XCTAssertEqual(image.encoding, .png)
      XCTAssertGreaterThan(image.metadata.videoObservation.revision, 0)
      XCTAssertEqual(image.metadata.pixelWidth, image.image.width)
      await session.stop()
      let data = try XCTUnwrap(image.encodedData)
      let source = try XCTUnwrap(CGImageSourceCreateWithData(data as CFData, nil))
      XCTAssertNotNil(CGImageSourceCreateImageAtIndex(source, 0, nil))
      XCTAssertNotNil(image.image.dataProvider?.data)
      do {
        _ = try await session.captureImage()
        XCTFail("Capture after stop succeeded")
      } catch ImageCaptureFailure.unavailable {}
    }
  #endif
}
