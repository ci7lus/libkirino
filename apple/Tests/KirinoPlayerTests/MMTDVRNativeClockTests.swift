// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MMTDVRNativeClockTests: XCTestCase, @unchecked Sendable {
  func testPositionedWorkerResolvesFirstRetainedMMTAccessUnit() throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let fixture = root.appendingPathComponent(".local/fixtures/bs4k-hlg.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: fixture.path), "MMT fixture missing")
    let file = try FileHandle(forReadingFrom: fixture.resolvingSymlinksInPath())
    defer { try? file.close() }
    let input = try LiveInputSession(
      request: .init(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 256 << 20))
    let scope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(pastBufferBytes: 64 << 20, futureBufferBytes: 0)), input: input)
    XCTAssertEqual(
      kirino_dvr_bind_source(scope.handle, KirinoSourceID(value: 901), 1, 1, nil), KIRINO_OK)
    var offset = 0
    while offset < 48 << 20 {
      let bytes = try XCTUnwrap(try file.read(upToCount: 256 << 10))
      XCTAssertFalse(bytes.isEmpty)
      if bytes.isEmpty { return }
      bytes.withUnsafeBytes {
        XCTAssertEqual(
          kirino_dvr_feed(
            scope.handle, $0.bindMemory(to: UInt8.self).baseAddress,
            bytes.count, UInt64(offset), nil), KIRINO_OK)
      }
      offset += bytes.count
    }
    XCTAssertEqual(kirino_dvr_finish(scope.handle, KIRINO_DVR_INPUT_ENDED, nil), KIRINO_OK)
    let snapshot = try scope.snapshot(lifecycle: .finished)
    var requested = try XCTUnwrap(snapshot.ranges.first).begin.native
    var receipt = KirinoDVRReaderResult()
    XCTAssertEqual(kirino_dvr_reader_create(scope.handle, &requested, &receipt, nil), KIRINO_OK)
    XCTAssertEqual(receipt.reason, KIRINO_DVR_AVAILABLE)
    let reader = try XCTUnwrap(receipt.reader)
    defer { kirino_dvr_reader_release(reader) }
    let analysis = try NativeAnalysis(
      identity: scope.identity, transport: .mmt, service: .automatic)
    var config = KirinoAppleWorkerConfig()
    config.start_mode = KIRINO_APPLE_START_POSITIONED_DVR
    config.demux.observer = analysis.handle
    config.decode.video_path = KIRINO_DECODE_PREFER_HARDWARE
    var source = kirino_dvr_reader_source(reader)
    var worker: OpaquePointer?
    let status = withUnsafePointer(to: &receipt.clock) {
      config.demux.dvr_clock = $0
      return openTestMediaWorker(&source, &config, &worker)
    }
    XCTAssertEqual(status, KIRINO_OK)
    let opened = try XCTUnwrap(worker)
    defer {
      kirino_apple_worker_destroy(opened)
      withExtendedLifetime(analysis) {}
    }
    for _ in 0..<1000 {
      var media: OpaquePointer?
      let status = receiveNextNativeMedia(opened, &media)
      if status == KIRINO_AGAIN { continue }
      XCTAssertEqual(status, KIRINO_OK)
      let owned = try XCTUnwrap(media)
      defer { kirino_apple_media_release(owned) }
      guard try XCTUnwrap(kirino_apple_media_view(owned)).pointee.kind == KIRINO_MEDIA_VIDEO else {
        continue
      }
      let sample = try XCTUnwrap(kirino_apple_media_sample(owned))
      let start = CMSampleBufferGetPresentationTimeStamp(sample)
      let duration = CMSampleBufferGetDuration(sample)
      let end = CMTimeAdd(start, duration)
      print(
        "MMT first decoded interval start=\(start.value)/\(start.timescale) duration=\(duration.value)/\(duration.timescale) end=\(end.value)/\(end.timescale)"
      )
      var proof: OpaquePointer?
      XCTAssertEqual(kirino_apple_media_detach_clock_proof(owned, &proof), KIRINO_OK)
      let detached = try XCTUnwrap(proof)
      defer { kirino_owned_clock_proof_release(detached) }
      var presented = KirinoDVRSourcePosition()
      XCTAssertEqual(kirino_owned_clock_proof_source_position(detached, &presented), KIRINO_OK)
      presented.reception_id = 1
      presented.connection_revision = 1
      presented.has_timeline_origin = receipt.clock.tlv.has_timeline_origin
      presented.timeline_origin_us = receipt.clock.tlv.timeline_origin_us
      XCTAssertEqual(presented.raw_observation.source.value, scope.identity.id.value)
      XCTAssertEqual(presented.tlv_raw_offset, requested.tlv.tlv_offset)
      var result = KirinoDVRPositionResult()
      XCTAssertEqual(
        kirino_dvr_resolve_source_position(scope.handle, &presented, &result, nil), KIRINO_OK)
      print(
        "MMT first decoded proof actual=\(presented.tlv_time.value)/\(presented.tlv_time.timescale) index=\(requested.tlv.pts)/\(requested.timescale) physical=\(presented.tlv_raw_offset) reason=\(result.reason)"
      )
      XCTAssertEqual(result.reason, KIRINO_DVR_AVAILABLE)
      guard result.reason == KIRINO_DVR_AVAILABLE else { return }
      XCTAssertEqual(result.position.tlv.pts, requested.tlv.pts)
      XCTAssertEqual(result.position.timescale, requested.timescale)
      var reopened = KirinoDVRReaderResult()
      XCTAssertEqual(
        kirino_dvr_reader_create(scope.handle, &result.position, &reopened, nil), KIRINO_OK)
      XCTAssertEqual(reopened.reason, KIRINO_DVR_AVAILABLE)
      kirino_dvr_reader_release(reopened.reader)
      return
    }
    XCTFail("No decoded video from the first retained access unit")
  }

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
