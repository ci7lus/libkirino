// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeClockTests: XCTestCase, @unchecked Sendable {
  private func check(_ filename: String, kinds: Set<UInt32>) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let driver = FileInput(url: root.appendingPathComponent(".local/fixtures/\(filename).ts"))
    _ = try await driver.open()
    try await withCheckedThrowingContinuation { (done: CheckedContinuation<Void, Error>) in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          defer { withExtendedLifetime(input) {} }
          var source = input.source
          var raw: OpaquePointer?
          inputAssertEqual(kirino_apple_worker_open(&source, nil, &raw), KIRINO_OK)
          var worker: OpaquePointer? = try XCTUnwrap(raw)
          var held: [OpaquePointer] = []
          defer {
            if let worker { kirino_apple_worker_destroy(worker) }
            for item in held { kirino_apple_media_release(item) }
          }
          let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
          defer { kirino_media_catalog_release(catalog) }
          let service = kirino_media_catalog_view(catalog)!.pointee.selected_service
          var ended = false
          for _ in 0..<10000 {
            var media: OpaquePointer?
            let status = kirino_apple_worker_next(worker, &media)
            if let media { held.append(media) }
            if status == KIRINO_END {
              ended = true
              break
            }
            inputAssertEqual(status, KIRINO_OK)
          }
          XCTAssertTrue(ended)
          var clock: OpaquePointer?
          var si: OpaquePointer?
          inputAssertEqual(kirino_apple_worker_clock_snapshot(worker, &clock), KIRINO_OK)
          inputAssertEqual(
            kirino_apple_worker_analysis_snapshot(worker, 0, &si), KIRINO_OK)
          defer {
            kirino_clock_snapshot_release(clock)
            kirino_si_snapshot_release(si)
          }
          kirino_apple_worker_destroy(worker)
          worker = nil
          var proved: Set<UInt32> = []
          for media in held {
            let view = kirino_apple_media_view(media)!.pointee
            let sample = try XCTUnwrap(kirino_apple_media_sample(media))
            let pts = CMSampleBufferGetPresentationTimeStamp(sample)
            var time = KirinoTime(
              value: pts.value, timescale: pts.timescale, epoch: view.epoch,
              valid: true)
            var result: OpaquePointer?
            inputAssertEqual(
              kirino_apple_media_program_projection(
                media, si, clock, service, 55, time, &result), KIRINO_OK)
            let value = try XCTUnwrap(kirino_program_projection_view(result)).pointee
            kirino_program_projection_release(result)
            if value.track.value == 0 { continue }
            proved.insert(view.kind.rawValue)
            inputAssertEqual(value.native_epoch, view.epoch)
            inputAssertEqual(value.presentation_epoch, 55)
            inputAssertEqual(value.track.value, view.track_id.value)
            XCTAssertTrue(
              value.reason == KIRINO_PROJECTION_NO_UTC
                || value.reason == KIRINO_PROJECTION_OUTSIDE_COVERAGE)
            time.epoch += 1
            inputAssertEqual(
              kirino_apple_media_program_projection(
                media, si, clock, service, 55, time, &result), KIRINO_OK)
            inputAssertEqual(
              kirino_program_projection_view(result)!.pointee.state,
              KIRINO_PROJECTION_STALE)
            kirino_program_projection_release(result)
          }
          inputAssertEqual(proved, kinds)
          done.resume()
        } catch { done.resume(throwing: error) }
      }
    }
  }
  func testProgressiveVideoAndAudioOwnClockEvidenceAfterWorkerDestruction() async throws {
    try await check(
      "avc-stereo", kinds: [KIRINO_MEDIA_VIDEO.rawValue, KIRINO_MEDIA_AUDIO.rawValue])
  }
  func testDeinterlacedFieldsKeepTheirInputClockEvidence() async throws {
    try await check("p3-interlaced", kinds: [KIRINO_MEDIA_VIDEO.rawValue])
  }
}
