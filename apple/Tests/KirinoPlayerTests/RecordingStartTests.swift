// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class RecordingStartTests: XCTestCase, @unchecked Sendable {
  func testDegradedRetainsDateAndClearsBothBounds() {
    var v = KirinoRecordingOriginView()
    v.estimated_utc = KirinoTime(value: 881, timescale: 10, epoch: 0, valid: true)
    v.state = KIRINO_RECORDING_ORIGIN_ESTIMATED
    v.precision = KIRINO_RECORDING_PRECISION_DEGRADED
    v.reason = KIRINO_RECORDING_REASON_CONTINUITY_LOST
    let value = RecordingStartInformation(v)
    XCTAssertEqual(value.estimatedDate!.timeIntervalSince1970, 88.1, accuracy: 0.000001)
    XCTAssertNil(value.lowerBound)
    XCTAssertNil(value.upperBound)
    XCTAssertEqual(value.precision, .degraded)
  }
  func testOriginSurvivesReopenButRejectsOldConnection() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let source = try PreparedSource(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/mpeg2-mono.ts"))))
    let first = try await source.open(purpose: .prepare)
    var config = KirinoAppleWorkerConfig()
    let firstMedia = try OpenedMediaInput(raw: first, prepared: source, config: &config)
    let origin = try XCTUnwrap(NativeRecordingOrigin(analysis: firstMedia.analysis.handle))
    XCTAssertTrue(source.adoptRecordingOrigin(origin, connection: first.connection))
    first.driver.cancel()
    await first.driver.join()
    let second = try await source.open(purpose: .recordingSeek)
    XCTAssertFalse(source.adoptRecordingOrigin(origin, connection: first.connection))
    let secondMedia = try OpenedMediaInput(raw: second, prepared: source, config: &config)
    XCTAssertEqual(
      NativeRecordingOrigin(analysis: secondMedia.analysis.handle)?.information.originIdentity,
      origin.information.originIdentity)
    second.driver.cancel()
    await second.driver.join()
  }
  func testByteSeekStartUsesDecodedSample() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let driver = FileInput(url: root.appendingPathComponent(".local/acceptance/byte-seek-vbr.ts"))
    let info = try await driver.open()
    let native = try NativeInput(driver)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    config.demux.selection = PlaybackServiceSelector.ts(serviceID: 1).native
    config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    config.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
    let requested = try XCTUnwrap(info.length) / 2
    config.seek_target.physical_byte = requested
    var raw: OpaquePointer?
    XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer { kirino_apple_worker_destroy(worker) }
    var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
    var found = false
    for _ in 0..<10000 {
      var step = KirinoAppleStepView()
      let status = kirino_apple_worker_step(worker, &demand, &step)
      if step.seek_start.kind == KIRINO_APPLE_SEEK_SAMPLE {
        XCTAssertGreaterThanOrEqual(
          step.seek_start.source_position.physical_offset, Int64(requested))
        XCTAssertTrue(step.seek_start.pts.valid)
        found = true
        break
      }
      for offer in [step.audio, step.video] where offer.available {
        var media: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK)
        kirino_apple_media_release(media)
      }
      if status != KIRINO_OK && status != KIRINO_AGAIN {
        XCTFail("byte seek status \(status)")
        break
      }
    }
    XCTAssertTrue(found)
    driver.cancel()
    await driver.join()
  }

}
