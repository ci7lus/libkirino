// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct ScaleMediaRecord: Equatable {
  let video: Bool
  let pts, duration: CMTime
  let frame: UInt64
  let index: UInt8
  let offset: Int64
  let width, height, bytes: Int
  var timing: String {
    "\(video):\(pts.value)/\(pts.timescale):\(duration.value)/\(duration.timescale):\(frame):\(index):\(offset)"
  }
}
private final class NativeScaleDriver {
  let input: FileInput
  let native: NativeInput
  let worker: OpaquePointer
  let scale: TestVideoScaler
  var records: [ScaleMediaRecord] = []
  var view = KirinoAppleStepView()
  var status = KIRINO_AGAIN
  private var pressureCopies: [CMSampleBuffer] = []
  init(
    _ fixture: String, height: UInt32, frames: Int = 32, maxKDBytes: Int? = nil,
    packetCount: Int = 0
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    input = FileInput(url: root.appendingPathComponent(".local/fixtures/\(fixture).ts"))
    _ = try await input.open()
    native = try NativeInput(input)
    scale = try TestVideoScaler(height: height, frames: frames)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    config.minimum_video_height = height
    config.video_budget = scale.budget
    config.decode.video_path = KIRINO_DECODE_SOFTWARE
    if let maxKDBytes { config.max_kd_bytes = maxKDBytes }
    config.max_packet_count = packetCount
    var raw: OpaquePointer?
    XCTAssertEqual(openTestMediaWorker(&source, &config, &raw), KIRINO_OK)
    worker = try XCTUnwrap(raw)
  }
  deinit {
    input.cancel()
    kirino_apple_worker_destroy(worker)
    withExtendedLifetime(native) {}
  }
  func step(
    audio: Bool = true, video: Bool = true, onVideo: ((CMSampleBuffer) throws -> Void)? = nil
  ) throws {
    try autoreleasepool {
      var demand = KirinoAppleDemand(audio: audio, video: video, position: .init())
      status = kirino_apple_worker_step(worker, &demand, &view)
      XCTAssertTrue(
        status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END, "status \(status)")
      for offer in [view.audio, view.video] where offer.available {
        var raw: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &raw), KIRINO_OK)
        let media = try XCTUnwrap(raw)
        defer { kirino_apple_media_release(media) }
        let sample = try XCTUnwrap(kirino_apple_media_sample(media))
        let pixel = CMSampleBufferGetImageBuffer(sample)
        if let pixel {
          XCTAssertEqual(offer.media.byte_count, CVPixelBufferGetDataSize(pixel))
          try onVideo?(sample)
        }
        records.append(
          ScaleMediaRecord(
            video: pixel != nil,
            pts: CMSampleBufferGetPresentationTimeStamp(sample),
            duration: CMSampleBufferGetDuration(sample),
            frame: offer.media.video_frame_serial, index: offer.media.video_output_index,
            offset: offer.media.source_position.physical_offset,
            width: pixel.map(CVPixelBufferGetWidth) ?? 0,
            height: pixel.map(CVPixelBufferGetHeight) ?? 0,
            bytes: offer.media.byte_count))
      }
    }
  }
  func holdCapacity(using sample: CMSampleBuffer) throws {
    for _ in 0..<512 {
      var copy: Unmanaged<CMSampleBuffer>?
      var bytes = 0
      let status = kirino_apple_copy_video_sample(
        sample, scale.budget, 32 * 1024 * 1024, &copy, &bytes)
      if status == KIRINO_AGAIN {
        XCTAssertNil(copy)
        XCTAssertFalse(pressureCopies.isEmpty)
        return
      }
      XCTAssertEqual(status, KIRINO_OK)
      pressureCopies.append(try XCTUnwrap(copy?.takeRetainedValue()))
    }
    XCTFail("finite image scope did not refuse independent copies")
  }
  func releasePressure() { pressureCopies.removeAll() }
  func releaseOnePressureImage() { pressureCopies.removeLast() }
  func drain() throws {
    for _ in 0..<8192 {
      try step()
      if status == KIRINO_END { return }
    }
    XCTFail(
      "native output did not reach EOF: status=\(status.rawValue) audio=\(view.audio_drained) video=\(view.video_drained) bytes=\(view.input_bytes) packets=\(view.audio_packet_count)/\(view.video_packet_count) records=\(records.count)"
    )
  }
  func disableVideo() throws {
    let catalog = try XCTUnwrap(kirino_apple_worker_media_catalog(worker))
    defer { kirino_media_catalog_release(catalog) }
    var command = KirinoVideoSelectionCommand()
    command.mode = KIRINO_SELECT_DISABLED
    command.source = kirino_media_catalog_view(catalog)!.pointee.source
    command.revision = 1
    var result = KirinoSelectionResult()
    XCTAssertEqual(kirino_apple_worker_select_video(worker, &command, &result), KIRINO_OK)
  }
}

final class NativeVideoScaleTests: XCTestCase, @unchecked Sendable {
  func testProgressiveFormatTransitionBypassesTheExistingSmallKDAllowance() async throws {
    let driver = try await NativeScaleDriver(
      "t06-progressive-transition", height: 0, maxKDBytes: 1024 * 1024)
    try driver.drain()
    let fields = driver.records.filter { $0.video && $0.width == 320 }
    let progressive = driver.records.filter { $0.video && $0.width == 3840 }
    XCTAssertEqual(fields.count, 12)
    XCTAssertTrue(fields.allSatisfy { $0.index == 1 || $0.index == 2 })
    XCTAssertEqual(progressive.count, 6)
    XCTAssertTrue(progressive.allSatisfy { $0.height == 2160 && $0.index == 0 })
    XCTAssertTrue(progressive.allSatisfy { $0.duration == CMTime(value: 1, timescale: 25) })
    XCTAssertFalse(driver.records.filter { !$0.video }.isEmpty)
  }
  func testProgressivePicturesInTheSameFormatStayInTheDeinterlacer() async throws {
    let driver = try await NativeScaleDriver("t07-progressive-in-interlaced", height: 0)
    var progressiveInKD = 0
    for _ in 0..<8192 {
      let before = driver.records.count
      try driver.step()
      if driver.records[before...].contains(where: { $0.video && $0.index == 0 })
        && driver.view.kd_intervals > 0
      {
        progressiveInKD += 1
      }
      if driver.status == KIRINO_END { break }
    }
    XCTAssertEqual(driver.status, KIRINO_END)
    let video = driver.records.filter(\.video)
    XCTAssertTrue(video.allSatisfy { $0.width == 320 && $0.height == 240 })
    XCTAssertEqual(video.filter { $0.index == 1 || $0.index == 2 }.count, 24)
    XCTAssertEqual(video.filter { $0.index == 0 }.count, 6)
    XCTAssertEqual(video.map(\.pts), video.map(\.pts).sorted { CMTimeCompare($0, $1) < 0 })
    // A bypass would destroy the deinterlacer and its queued intervals first.
    XCTAssertGreaterThan(progressiveInKD, 0)
  }
  func testProgressiveAndKDOffersUseScaledBytesAndStableIdentity() async throws {
    for fixture in ["avc-stereo", "audio-delivery-interlaced"] {
      let baseline = try await NativeScaleDriver(fixture, height: 0)
      try baseline.drain()
      let scaled = try await NativeScaleDriver(fixture, height: 540)
      try scaled.drain()
      for video in [false, true] {
        XCTAssertEqual(
          baseline.records.filter { $0.video == video }.map(\.timing),
          scaled.records.filter { $0.video == video }.map(\.timing))
      }
      let frames = scaled.records.filter(\.video)
      XCTAssertFalse(frames.isEmpty)
      XCTAssertTrue(frames.allSatisfy { $0.width == 720 && $0.height == 540 })
    }
  }
  func testBlockedKDOfferResumesWithoutLosingAField() async throws {
    let baseline = try await NativeScaleDriver("audio-delivery-interlaced", height: 540)
    try baseline.drain()
    let blocked = try await NativeScaleDriver("audio-delivery-interlaced", height: 540)
    var held: Unmanaged<CMSampleBuffer>?
    for _ in 0..<4096 {
      try blocked.step(onVideo: {
        held = .passRetained($0)
        try blocked.holdCapacity(using: $0)
      })
      if held != nil { break }
    }
    XCTAssertNotNil(held)
    for _ in 0..<64 {
      try blocked.step(audio: false)
      if !blocked.view.did_work { break }
    }
    let inputBytes = blocked.view.input_bytes
    let frames = blocked.view.produced_video_frames
    for _ in 0..<3 {
      try blocked.step(audio: false)
      XCTAssertFalse(blocked.view.did_work)
      XCTAssertEqual(blocked.view.input_bytes, inputBytes)
      XCTAssertEqual(blocked.view.produced_video_frames, frames)
    }
    blocked.releasePressure()
    held?.release()
    held = nil
    let oldCount = blocked.records.filter(\.video).count
    try blocked.step(audio: false)
    XCTAssertTrue(blocked.view.did_work)
    XCTAssertEqual(blocked.records.filter(\.video).count, oldCount + 1)
    try blocked.drain()
    XCTAssertEqual(blocked.records.filter(\.video), baseline.records.filter(\.video))
    XCTAssertEqual(blocked.records.filter { !$0.video }, baseline.records.filter { !$0.video })
  }
  func testScaleResetRetiresOldPendingAndPreservesAudio() async throws {
    let baseline = try await NativeScaleDriver("audio-delivery-interlaced", height: 0)
    try baseline.drain()
    XCTAssertFalse(baseline.records.filter { !$0.video }.isEmpty)
    let driver = try await NativeScaleDriver("audio-delivery-interlaced", height: 540)
    var held: Unmanaged<CMSampleBuffer>?
    for _ in 0..<4096 {
      try driver.step(onVideo: {
        held = .passRetained($0)
        try driver.holdCapacity(using: $0)
      })
      if held != nil { break }
    }
    for _ in 0..<64 {
      try driver.step(audio: false)
      if !driver.view.did_work { break }
    }
    let count = driver.records.filter(\.video).count
    try driver.disableVideo()
    driver.releasePressure()
    held?.release()
    held = nil
    try driver.drain()
    XCTAssertEqual(driver.records.filter(\.video).count, count)
    XCTAssertEqual(
      driver.records.filter { !$0.video }.map(\.timing),
      baseline.records.filter { !$0.video }.map(\.timing))
  }
  func testPendingVideoConversionPreservesIndependentAudioProgress() async throws {
    let baseline = try await NativeScaleDriver("avc-stereo", height: 0)
    try baseline.drain()
    let driver = try await NativeScaleDriver("avc-stereo", height: 0)
    var held: Unmanaged<CMSampleBuffer>?
    for _ in 0..<1024 {
      try driver.step(onVideo: {
        held = .passRetained($0)
        try driver.holdCapacity(using: $0)
      })
      if held != nil { break }
    }
    XCTAssertNotNil(held)
    driver.releaseOnePressureImage()
    let audioBefore = driver.records.filter { !$0.video }.count
    for _ in 0..<1024 {
      try driver.step()
      if driver.view.audio_drained { break }
    }
    XCTAssertTrue(driver.view.pending_video_input)
    XCTAssertGreaterThan(driver.records.filter { !$0.video }.count, audioBefore)
    XCTAssertEqual(
      driver.records.filter { !$0.video }.map(\.timing),
      baseline.records.filter { !$0.video }.map(\.timing))
    driver.releasePressure()
    held?.release()
    held = nil
    try driver.drain()
    XCTAssertEqual(driver.records.filter(\.video), baseline.records.filter(\.video))
  }
  func testVideoRecoveryDiscardsTheFrameHeldForConversion() async throws {
    let baseline = try await NativeScaleDriver("group3-images", height: 0)
    try baseline.drain()
    let reference = baseline.records.filter(\.video).map(\.pts)
    let driver = try await NativeScaleDriver("group3-images", height: 0, packetCount: 16)
    var held: Unmanaged<CMSampleBuffer>?
    for _ in 0..<1024 {
      try driver.step(onVideo: {
        held = .passRetained($0)
        try driver.holdCapacity(using: $0)
      })
      if held != nil { break }
    }
    XCTAssertNotNil(held)
    driver.releaseOnePressureImage()
    let heldPTS = try XCTUnwrap(driver.records.last(where: \.video)).pts
    let successor = try XCTUnwrap(reference.firstIndex(of: heldPTS).map { reference[$0 + 1] })
    let overflows = driver.view.video_overflows
    var pending = false
    var recovered = driver.records.count
    for _ in 0..<4096 {
      pending = pending || driver.view.pending_video_input
      recovered = driver.records.count
      try driver.step()
      // Recovery releases converter storage, so a held frame could be
      // offered within the same step.
      if pending && driver.view.video_overflows > overflows { break }
      if driver.status == KIRINO_END { break }
    }
    XCTAssertTrue(pending)
    XCTAssertGreaterThan(driver.view.video_overflows, overflows)
    driver.releasePressure()
    held?.release()
    held = nil
    try driver.drain()
    let after = driver.records[recovered...].filter(\.video).map(\.pts)
    // Recovery restarts at a later random access point; the frame that was
    // waiting for conversion belongs to the discarded generation.
    XCTAssertFalse(after.isEmpty)
    XCTAssertFalse(after.contains(successor))
  }
  func testDisabledVideoDoesNotAllocateScaleResources() async throws {
    let driver = try await NativeScaleDriver("avc-stereo", height: 540)
    try driver.disableVideo()
    try driver.drain()
    XCTAssertFalse(driver.records.isEmpty)
    XCTAssertTrue(driver.records.allSatisfy { !$0.video })
    XCTAssertEqual(driver.scale.usage.images, 0)
    XCTAssertEqual(driver.scale.usage.cache_bytes, 0)
  }
  func testAudioOnlyDoesNotAllocateScaleResources() async throws {
    let driver = try await NativeScaleDriver("p3-audio-only", height: 540)
    try driver.drain()
    XCTAssertFalse(driver.records.isEmpty)
    XCTAssertTrue(driver.records.allSatisfy { !$0.video })
    XCTAssertEqual(driver.scale.usage.images, 0)
    XCTAssertEqual(driver.scale.usage.cache_bytes, 0)
  }
}
