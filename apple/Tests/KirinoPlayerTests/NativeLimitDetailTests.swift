// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeLimitDetailTests: XCTestCase, @unchecked Sendable {
  private struct Outcome {
    var status = KIRINO_AGAIN
    var failure = KirinoAppleFailureDetail()
    var limit: KirinoAppleLimitDetail { failure.limit }
  }

  private func run(
    _ fixture: String, audio: Bool = true, video: Bool = true,
    configure: (inout KirinoAppleWorkerConfig) -> Void = { _ in }
  ) async throws -> Outcome {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let input = FileInput(url: root.appendingPathComponent(".local/fixtures/\(fixture)"))
    _ = try await input.open()
    defer { input.cancel() }
    let native = try NativeInput(input)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    configure(&config)
    var raw: OpaquePointer?
    XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer {
      kirino_apple_worker_destroy(worker)
      withExtendedLifetime(native) {}
    }
    var demand = KirinoAppleDemand(audio: audio, video: video, position: .init())
    var outcome = Outcome()
    for _ in 0..<20000 {
      var view = KirinoAppleStepView()
      outcome.status = kirino_apple_worker_step(worker, &demand, &view)
      outcome.failure = view.failure
      if outcome.status != KIRINO_OK && outcome.status != KIRINO_AGAIN { break }
      for offer in [view.audio, view.video] where offer.available {
        var media: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media), KIRINO_OK)
        if let media { kirino_apple_media_release(media) }
      }
    }
    return outcome
  }

  func testCompletedPlaybackReportsNoBudget() async throws {
    let outcome = try await run("group3-images.ts")
    XCTAssertEqual(outcome.status, KIRINO_END)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_NONE)
  }

  func testUnconsumedAudioReportsItsPacketByteBudget() async throws {
    let outcome = try await run("group3-images.ts", audio: false) {
      $0.max_audio_packet_bytes = 256 * 1024
    }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.failure.operation, KIRINO_APPLE_FAILURE_WORKER_STEP)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_PACKET_BYTES)
    XCTAssertEqual(outcome.limit.kind, KIRINO_MEDIA_AUDIO)
    XCTAssertTrue(
      outcome.limit.limit_valid && outcome.limit.used_valid && outcome.limit.requested_valid)
    XCTAssertEqual(outcome.limit.limit, 256 * 1024)
    XCTAssertGreaterThan(outcome.limit.used + outcome.limit.requested, outcome.limit.limit)
  }

  func testOpenReportsThePacketBudgetThatRefusedPreparation() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let input = FileInput(url: root.appendingPathComponent(".local/fixtures/group3-images.ts"))
    _ = try await input.open()
    defer { input.cancel() }
    let native = try NativeInput(input)
    var source = native.source
    var failure = KirinoAppleFailureDetail()
    var raw: OpaquePointer?
    let status = withUnsafeMutablePointer(to: &failure) { detail in
      var config = KirinoAppleWorkerConfig()
      config.max_audio_packet_bytes = 64
      config.failure_result = detail
      return openTestMediaWorker(&source, &config, &raw)
    }
    withExtendedLifetime(native) {}
    XCTAssertNil(raw)
    XCTAssertEqual(status, KIRINO_LIMIT)
    XCTAssertEqual(failure.operation, KIRINO_APPLE_FAILURE_WORKER_OPEN)
    XCTAssertEqual(failure.limit.budget, KIRINO_APPLE_BUDGET_PACKET_BYTES)
    XCTAssertEqual(failure.limit.kind, KIRINO_MEDIA_AUDIO)
    XCTAssertTrue(failure.limit.limit_valid && failure.limit.requested_valid)
    XCTAssertEqual(failure.limit.limit, 64)
    XCTAssertGreaterThan(failure.limit.requested, 64)
  }

  func testUnconsumedAudioReportsItsPacketCountBudget() async throws {
    let outcome = try await run("group3-images.ts", audio: false) { $0.max_packet_count = 2 }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_PACKET_COUNT)
    XCTAssertEqual(outcome.limit.kind, KIRINO_MEDIA_AUDIO)
    XCTAssertTrue(outcome.limit.limit_valid && outcome.limit.used_valid)
    XCTAssertEqual(outcome.limit.limit, 2)
    XCTAssertGreaterThanOrEqual(outcome.limit.used, 2)
  }

  func testSeekPrerollReportsTheWorkerReadBound() async throws {
    let bound: UInt64 = 192 * 1024
    let outcome = try await run("group3-images.ts") {
      $0.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      $0.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
      $0.seek_target.media_time = .init(value: 8000, timescale: 1000, epoch: 0, valid: true)
      $0.seek_preroll_milliseconds = 2000
      $0.demux.max_recovery_bytes = bound
    }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_INPUT)
    XCTAssertEqual(outcome.limit.reason, KIRINO_APPLE_INPUT_LIMIT_BYTES.rawValue)
    XCTAssertTrue(
      outcome.limit.limit_valid && outcome.limit.used_valid && outcome.limit.requested_valid)
    XCTAssertEqual(outcome.limit.limit, bound)
    XCTAssertEqual(outcome.limit.used, bound)
    XCTAssertGreaterThan(outcome.limit.requested, 0)
  }

  func testByteSeekPrerollReportsTheReaderBound() async throws {
    let bound: UInt64 = 32 * 1024
    let outcome = try await run("group3-images.ts") {
      $0.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      $0.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
      $0.seek_target.physical_byte = 600 * 1024
      $0.demux.max_recovery_bytes = bound
    }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_INPUT)
    XCTAssertEqual(outcome.limit.reason, KIRINO_APPLE_INPUT_LIMIT_BYTES.rawValue)
    XCTAssertFalse(outcome.limit.limit_valid)
    XCTAssertTrue(outcome.limit.used_valid)
    XCTAssertEqual(outcome.limit.used, bound)
  }

  func testDeinterlacerReportsItsPendingByteBound() async throws {
    let outcome = try await run("group3-1080i.ts") { $0.max_kd_bytes = 1 }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_DEINTERLACE)
    XCTAssertEqual(outcome.limit.kind, KIRINO_MEDIA_VIDEO)
    XCTAssertTrue(outcome.limit.limit_valid && outcome.limit.requested_valid)
    XCTAssertEqual(outcome.limit.limit, 1)
    XCTAssertGreaterThanOrEqual(outcome.limit.requested, 1920 * 1080 * 3 / 2)
  }

  func testDecoderFrameBoundReportsTheDecoderReason() async throws {
    let outcome = try await run("group3-1080i.ts") { $0.decode.max_frame_bytes = 1024 * 1024 }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_DECODER)
    XCTAssertEqual(outcome.limit.kind, KIRINO_MEDIA_VIDEO)
    XCTAssertEqual(outcome.limit.reason, KIRINO_DECODE_RESOURCE_LIMIT.rawValue)
  }

  func testScaledFrameReportsItsSizeAndKeepsTheConversionOperation() async throws {
    var raw: OpaquePointer?
    var policy = KirinoVideoLimits(
      max_image_bytes: 32 * 1024 * 1024, max_bytes: 224 * 1024 * 1024, max_images: 34)
    XCTAssertEqual(kirino_video_budget_create(&policy, &raw), KIRINO_OK)
    let images = try XCTUnwrap(raw)
    defer { kirino_video_budget_release(images) }
    let outcome = try await run("p3-video-only.ts") {
      $0.video_budget = images
      $0.minimum_video_height = 2160
      $0.decode.max_frame_bytes = 1024 * 1024
    }
    XCTAssertEqual(outcome.status, KIRINO_LIMIT)
    XCTAssertEqual(outcome.failure.operation, KIRINO_APPLE_FAILURE_FRAME_CONVERSION)
    XCTAssertEqual(outcome.limit.budget, KIRINO_APPLE_BUDGET_FRAME_BYTES)
    XCTAssertEqual(outcome.limit.kind, KIRINO_MEDIA_VIDEO)
    XCTAssertTrue(outcome.limit.limit_valid && outcome.limit.requested_valid)
    XCTAssertFalse(outcome.limit.used_valid)
    XCTAssertEqual(outcome.limit.limit, 1024 * 1024)
    XCTAssertGreaterThan(outcome.limit.requested, outcome.limit.limit)
  }
}
