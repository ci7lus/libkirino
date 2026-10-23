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
            let status = receiveNextNativeMedia(worker, &media)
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
          var compact: OpaquePointer?
          inputAssertEqual(
            kirino_apple_worker_clock_publication(worker, &compact), KIRINO_OK)
          defer { kirino_clock_publication_release(compact) }
          kirino_apple_worker_destroy(worker)
          worker = nil
          let videos = held.compactMap { kirino_apple_media_view($0)?.pointee }
            .filter { $0.kind == KIRINO_MEDIA_VIDEO }
          XCTAssertFalse(videos.isEmpty)
          XCTAssertEqual(Set(videos.map(\.video_sample_serial)).count, videos.count)
          XCTAssertTrue(
            videos.allSatisfy {
              $0.video_sample_serial > 0 && $0.video_frame_serial > 0
            })
          if filename == "p3-interlaced" {
            let frames = Dictionary(grouping: videos, by: \.video_frame_serial)
            XCTAssertTrue(
              frames.values.contains { $0.map(\.video_output_index) == [1, 2] })
            XCTAssertTrue(videos.allSatisfy { [1, 2].contains($0.video_output_index) })
          } else {
            XCTAssertTrue(videos.allSatisfy { $0.video_output_index == 0 })
          }
          XCTAssertTrue(
            videos.allSatisfy {
              $0.source_position.observation.source.value > 0
                && $0.source_position.physical_offset >= 0
            })
          if filename == "p3-interlaced" {
            for fields in Dictionary(grouping: videos, by: \.video_frame_serial).values {
              XCTAssertEqual(Set(fields.map { $0.source_position.physical_offset }).count, 1)
            }
          }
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
          var detached: [(OpaquePointer, KirinoAppleMediaView, KirinoTime)] = []
          for m in held {
            var proof: OpaquePointer?
            inputAssertEqual(
              kirino_apple_media_detach_clock_proof(m, &proof), KIRINO_OK)
            if let proof, let v = kirino_apple_media_view(m)?.pointee,
              let sample = kirino_apple_media_sample(m)
            {
              let pts = CMSampleBufferGetPresentationTimeStamp(sample)
              detached.append(
                (
                  proof, v,
                  KirinoTime(
                    value: pts.value, timescale: pts.timescale, epoch: v.epoch,
                    valid: true)
                ))
            }
            kirino_apple_media_release(m)
          }
          held.removeAll()
          var detachedKinds: Set<UInt32> = []
          var broadcastKinds: Set<UInt32> = []
          var clockedKinds: Set<UInt32> = []
          for (proof, v, t) in detached {
            defer { kirino_owned_clock_proof_release(proof) }
            var projected: OpaquePointer?
            inputAssertEqual(
              kirino_owned_clock_proof_project(
                proof, si, compact, service, v.track_id, v.epoch, 55, t, &projected),
              KIRINO_OK)
            let result = try XCTUnwrap(kirino_program_projection_view(projected))
              .pointee
            kirino_program_projection_release(projected)
            var broadcast = KirinoBroadcastPresentedClock()
            inputAssertEqual(
              kirino_owned_clock_proof_broadcast(
                proof, si, compact, service, v.track_id, v.epoch, 55, t, &broadcast),
              KIRINO_OK)
            if result.reason == KIRINO_PROJECTION_NO_UTC {
              clockedKinds.insert(v.kind.rawValue)
              XCTAssertTrue(broadcast.valid)
            }
            if broadcast.valid {
              broadcastKinds.insert(v.kind.rawValue)
              inputAssertEqual(
                broadcast.observation.source.value, service.source.value)
              inputAssertEqual(broadcast.service.value, service.value)
              XCTAssertLessThan(broadcast.stc_90khz, 1 << 33)
            }
            var foreign = t
            foreign.epoch += 1
            var rejected = KirinoBroadcastPresentedClock()
            inputAssertEqual(
              kirino_owned_clock_proof_broadcast(
                proof, si, compact, service, v.track_id, v.epoch, 55, foreign,
                &rejected), KIRINO_OK)
            XCTAssertFalse(rejected.valid)
            if result.track.value != 0 {
              detachedKinds.insert(v.kind.rawValue)
              inputAssertEqual(result.native_epoch, v.epoch)
              inputAssertEqual(result.presentation_epoch, 55)
              XCTAssertTrue(
                result.reason == KIRINO_PROJECTION_NO_UTC
                  || result.reason == KIRINO_PROJECTION_OUTSIDE_COVERAGE)
            }
          }
          inputAssertEqual(detachedKinds, kinds)
          inputAssertEqual(broadcastKinds, clockedKinds)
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
