// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeWorkerProgressTests: XCTestCase, @unchecked Sendable {
  private func withWorker(
    seek: Bool = false, _ body: (OpaquePointer) throws -> Void
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let input = FileInput(url: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    _ = try await input.open()
    defer { input.cancel() }
    let native = try NativeInput(input)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    if seek {
      config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      config.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
      config.seek_target.media_time = .init(value: 6250, timescale: 1000, epoch: 0, valid: true)
      config.seek_preroll_milliseconds = 2000
    }
    var raw: OpaquePointer?
    XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer {
      kirino_apple_worker_destroy(worker)
      withExtendedLifetime(native) {}
    }
    try body(worker)
  }

  func testCompatiblePicturesShareTheirVideoFormatDescription() async throws {
    try await withWorker { worker in
      var demand = KirinoAppleDemand(audio: false, video: true, position: .init())
      var view = KirinoAppleStepView()
      var descriptions: [CMVideoFormatDescription] = []
      for _ in 0..<4096 {
        _ = kirino_apple_worker_step(worker, &demand, &view)
        guard view.video.available else { continue }
        var raw: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, KIRINO_MEDIA_VIDEO, view.video.sequence, &raw),
          KIRINO_OK)
        let media = try XCTUnwrap(raw)
        defer { kirino_apple_media_release(media) }
        let sample = try XCTUnwrap(kirino_apple_media_sample(media))
        let description = try XCTUnwrap(CMSampleBufferGetFormatDescription(sample))
        let image = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
        var expected: CMVideoFormatDescription?
        XCTAssertEqual(
          CMVideoFormatDescriptionCreateForImageBuffer(
            allocator: nil, imageBuffer: image, formatDescriptionOut: &expected), noErr)
        XCTAssertTrue(
          CMFormatDescriptionEqual(description, otherFormatDescription: try XCTUnwrap(expected)))
        descriptions.append(description)
        if descriptions.count == 2 { break }
      }
      XCTAssertEqual(descriptions.count, 2)
      XCTAssertTrue(descriptions.first === descriptions.last)
    }
  }

  func testPrerollAdvancesWithoutOutput() async throws {
    try await withWorker(seek: true) { worker in
      var demand = KirinoAppleDemand(audio: true, video: true, position: .init())
      var emptyProgress = 0
      for _ in 0..<4096 {
        var view = KirinoAppleStepView()
        let status = kirino_apple_worker_step(worker, &demand, &view)
        XCTAssertTrue(status == KIRINO_OK || status == KIRINO_AGAIN)
        if !view.audio.available && !view.video.available && view.did_work {
          emptyProgress += 1

        }
        if view.seek_start.kind == KIRINO_APPLE_SEEK_SAMPLE { break }
        for offer in [view.audio, view.video] where offer.available {
          var media: OpaquePointer?
          XCTAssertEqual(
            kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK
          )
          if let media { kirino_apple_media_release(media) }
        }
      }
      XCTAssertGreaterThan(emptyProgress, 0)
    }
  }

  func testBufferedFrameWorkNeedsNoNewInputRead() async throws {
    try await withWorker { worker in
      var demand = KirinoAppleDemand(audio: true, video: false, position: .init())
      var view = KirinoAppleStepView()
      for _ in 0..<4096 {
        _ = kirino_apple_worker_step(worker, &demand, &view)
        if view.audio.available { break }
      }
      XCTAssertTrue(view.audio.available)
      demand.audio = false
      demand.video = true
      var bufferedWork = false
      for _ in 0..<4096 {
        let bytes = view.input_bytes
        _ = kirino_apple_worker_step(worker, &demand, &view)
        if view.did_work && view.input_bytes == bytes {
          bufferedWork = true
          break
        }
        if view.video.available {
          var media: OpaquePointer?
          _ = kirino_apple_worker_receive(worker, KIRINO_MEDIA_VIDEO, view.video.sequence, &media)
          if let media { kirino_apple_media_release(media) }
        }
      }
      XCTAssertTrue(bufferedWork)
    }
  }

  func testUnchangedBackpressuredOfferDoesNotClaimWork() async throws {
    try await withWorker { worker in
      var demand = KirinoAppleDemand(audio: false, video: true, position: .init())
      var first = KirinoAppleStepView()
      for _ in 0..<4096 {
        _ = kirino_apple_worker_step(worker, &demand, &first)
        if first.video.available { break }
      }
      XCTAssertTrue(first.video.available)
      var repeated = KirinoAppleStepView()
      _ = kirino_apple_worker_step(worker, &demand, &repeated)
      XCTAssertEqual(repeated.video.sequence, first.video.sequence)
      XCTAssertEqual(repeated.input_bytes, first.input_bytes)
      XCTAssertFalse(repeated.did_work)
    }
  }

  func testDisabledDemandHasNoRepeatedWork() async throws {
    try await withWorker { worker in
      var demand = KirinoAppleDemand(audio: false, video: false, position: .init())
      var view = KirinoAppleStepView()
      for _ in 0..<3 { _ = kirino_apple_worker_step(worker, &demand, &view) }
      XCTAssertFalse(view.did_work)
      XCTAssertFalse(view.audio.available)
      XCTAssertFalse(view.video.available)
    }
  }
}
