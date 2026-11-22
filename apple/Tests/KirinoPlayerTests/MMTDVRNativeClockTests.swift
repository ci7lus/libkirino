// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTDVRNativeClockTests: XCTestCase, @unchecked Sendable {
  func testDetachedClockProofResolvesPresentedAccessUnitAfterWorkerDestruction() async throws {
    let bytes = MMTApplicationLiveFixture(entry: .broadcast)
      .recording(groups: 1..<3, applications: false)
    let file = FileManager.default.temporaryDirectory
      .appendingPathComponent(UUID().uuidString + ".mmts")
    try bytes.write(to: file)
    defer { try? FileManager.default.removeItem(at: file) }
    let driver = FileInput(url: file)
    _ = try await driver.open()
    try await withCheckedThrowingContinuation { (done: CheckedContinuation<Void, Error>) in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          defer { withExtendedLifetime(input) {} }
          var source = input.source
          var worker: OpaquePointer?
          XCTAssertEqual(openTestMediaWorker(&source, nil, &worker), KIRINO_OK)
          _ = try XCTUnwrap(worker)
          var proofs: [(OpaquePointer, KirinoAppleMediaView)] = []
          defer {
            if let worker { kirino_apple_worker_destroy(worker) }
            for proof in proofs { kirino_owned_clock_proof_release(proof.0) }
          }
          var ended = false
          for _ in 0..<1000 {
            var media: OpaquePointer?
            let status = receiveNextNativeMedia(worker, &media)
            if status == KIRINO_END {
              ended = true
              break
            }
            XCTAssertEqual(status, KIRINO_OK)
            let owned = try XCTUnwrap(media)
            defer { kirino_apple_media_release(owned) }
            var proof: OpaquePointer?
            XCTAssertEqual(kirino_apple_media_detach_clock_proof(owned, &proof), KIRINO_OK)
            if let proof {
              proofs.append((proof, try XCTUnwrap(kirino_apple_media_view(owned)).pointee))
            }
          }
          XCTAssertTrue(ended)
          var origin: Int64 = 0
          XCTAssertEqual(kirino_apple_worker_mmt_timeline_origin(worker, &origin), KIRINO_OK)
          kirino_apple_worker_destroy(worker)
          worker = nil

          let observation = try XCTUnwrap(proofs.first).1.source_position.observation
          var limits = try DVRConfiguration(
            buffers: .init(pastBufferBytes: 8 << 20, futureBufferBytes: 1 << 20)
          ).native
          var history: OpaquePointer?
          XCTAssertEqual(kirino_dvr_create(nil, &limits, &history, nil), KIRINO_OK)
          defer { kirino_dvr_release(history) }
          XCTAssertEqual(kirino_dvr_bind_source(history, observation.source, 1, 1, nil), KIRINO_OK)
          bytes.withUnsafeBytes {
            XCTAssertEqual(
              kirino_dvr_feed(
                history,
                $0.bindMemory(to: UInt8.self).baseAddress, $0.count, 0, nil), KIRINO_OK)
          }
          var resolvedKinds: Set<UInt32> = []
          for (proof, view) in proofs {
            var position = KirinoDVRSourcePosition()
            XCTAssertEqual(kirino_owned_clock_proof_source_position(proof, &position), KIRINO_OK)
            guard position.tlv_time.value >= Int64(position.tlv_time.timescale) / 4,
              position.tlv_time.value < Int64(position.tlv_time.timescale) * 3 / 5,
              !resolvedKinds.contains(view.kind.rawValue)
            else { continue }
            XCTAssertEqual(position.transport, KIRINO_DVR_TRANSPORT_TLV)
            XCTAssertEqual(
              position.raw_observation.source.value,
              view.source_position.observation.source.value)
            XCTAssertGreaterThan(position.raw_observation.acquisition_epoch, 0)
            XCTAssertGreaterThanOrEqual(view.source_position.physical_offset, 0)
            XCTAssertEqual(position.tlv_raw_offset, UInt64(view.source_position.physical_offset))
            position.reception_id = 1
            position.connection_revision = 1
            position.has_timeline_origin = true
            position.timeline_origin_us = origin
            var result = KirinoDVRPositionResult()
            XCTAssertEqual(
              kirino_dvr_resolve_source_position(history, &position, &result, nil), KIRINO_OK)
            XCTAssertEqual(result.reason, KIRINO_DVR_AVAILABLE)
            resolvedKinds.insert(view.kind.rawValue)
          }
          XCTAssertEqual(resolvedKinds, [KIRINO_MEDIA_VIDEO.rawValue, KIRINO_MEDIA_AUDIO.rawValue])
          done.resume()
        } catch { done.resume(throwing: error) }
      }
    }
  }
}
