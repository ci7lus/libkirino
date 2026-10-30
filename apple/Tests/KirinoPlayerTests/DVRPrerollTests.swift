// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRPrerollTests: XCTestCase, @unchecked Sendable {
  func testPositionedDVRPrerollsNegativeExpandedTargetWithoutSecondSeek() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(contentsOf: root.appendingPathComponent(".local/fixtures/avc-stereo.ts"))
    let input = try LiveInputSession(
      request: HTTPRequest(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 128 * 1024 * 1024))
    var limits = DVRResourceLimits(maxTotalBytes: 64 * 1024 * 1024)
    limits.indexBytes = 8 * 1024 * 1024
    let scope = try NativeDVRScope(
      configuration: .init(
        buffers: .init(
          pastBufferBytes: data.count + 188,
          futureBufferBytes: 0), resourceLimits: limits), input: input)
    try data.withUnsafeBytes {
      try checkDVRResult(
        kirino_dvr_feed(
          scope.handle,
          $0.bindMemory(to: UInt8.self).baseAddress, data.count, 0, nil), operation: .feed,
        stage: .feed)
    }
    try checkDVRResult(
      kirino_dvr_finish(scope.handle, KIRINO_DVR_INPUT_ENDED, nil), operation: .finish,
      stage: .finish)
    try await withCheckedThrowingContinuation { (done: CheckedContinuation<Void, Error>) in
      DispatchQueue.global().async {
        do {
          let snapshot = try scope.snapshot(lifecycle: .finished)
          let range = try XCTUnwrap(snapshot.ranges.first)
          let position = try snapshot.position(
            in: 0,
            at: PlaybackTime(
              value: range.begin.time.value + 72000,
              timescale: 90000, epoch: range.begin.time.epoch))
          var request = position.native
          var receipt = KirinoDVRReaderResult()
          try checkDVRResult(
            kirino_dvr_reader_create(scope.handle, &request, &receipt, nil), operation: .reader,
            stage: .readerCreate)
          let reader = try XCTUnwrap(receipt.reader)
          defer { kirino_dvr_reader_release(reader) }
          var source = kirino_dvr_reader_source(reader)
          var clock = receipt.clock
          clock.expanded_pcr90k -= 1 << 33
          clock.target_pts90k -= 1 << 33
          let target = CMTime(value: clock.target_pts90k, timescale: 90000)
          let analysis = try NativeAnalysis(
            identity: scope.identity, transport: .ts, service: .ts(serviceID: clock.ts_service_id))
          var config = KirinoAppleWorkerConfig()
          config.start_mode = KIRINO_APPLE_START_POSITIONED_DVR
          config.demux.observer = analysis.handle
          config.demux.selection = PlaybackServiceSelector.ts(serviceID: clock.ts_service_id).native
          config.decode.video_path = KIRINO_DECODE_SOFTWARE
          var worker: OpaquePointer?
          let status = withUnsafePointer(to: &clock) {
            config.demux.dvr_clock = $0
            return openTestMediaWorker(&source, &config, &worker)
          }
          try checkDVRResult(status, operation: .reader, stage: .readerCreate)
          let opened = try XCTUnwrap(worker)
          defer {
            kirino_apple_worker_destroy(opened)
            withExtendedLifetime(analysis) {}
          }
          var kinds = Set<UInt32>()
          for _ in 0..<10000 {
            var media: OpaquePointer?
            let status = receiveNextNativeMedia(opened, &media)
            if status == KIRINO_END { break }
            try checkDVRResult(status, operation: .reader, stage: .readerCreate)
            let owned = try XCTUnwrap(media)
            defer { kirino_apple_media_release(owned) }
            let view = kirino_apple_media_view(owned)!.pointee
            let sample = kirino_apple_media_sample(owned)!
            let pts = CMSampleBufferGetPresentationTimeStamp(sample)
            let duration = CMSampleBufferGetDuration(sample)
            XCTAssertEqual(view.epoch, 0)
            XCTAssertLessThan(CMTimeCompare(pts, .zero), 0)
            XCTAssertGreaterThan(CMTimeCompare(CMTimeAdd(pts, duration), target), 0)
            kinds.insert(view.kind.rawValue)
          }
          XCTAssertTrue(kinds.contains(KIRINO_MEDIA_VIDEO.rawValue))
          XCTAssertTrue(kinds.contains(KIRINO_MEDIA_AUDIO.rawValue))
          done.resume()
        } catch { done.resume(throwing: error) }
      }
    }
  }
}
