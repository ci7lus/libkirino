// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct VideoOutputRecord: Equatable {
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
private final class NativeOutputDriver {
  let input: FileInput
  let native: NativeInput
  let worker: OpaquePointer
  let budget: OpaquePointer
  var usage: KirinoVideoUsage {
    var value = KirinoVideoUsage()
    kirino_video_budget_usage(budget, &value)
    return value
  }
  var records: [VideoOutputRecord] = []
  var view = KirinoAppleStepView()
  var status = KIRINO_AGAIN
  private var pressureCopies: [CMSampleBuffer] = []
  init(
    _ fixture: String, maxKDBytes: Int? = nil,
    packetCount: Int = 0, deinterlace: DeinterlaceMode = .init(), seek: CMTime? = nil
  ) async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    input = FileInput(url: root.appendingPathComponent(".local/fixtures/\(fixture).ts"))
    _ = try await input.open()
    native = try NativeInput(input)
    var pointer: OpaquePointer?
    var limits = KirinoVideoLimits(max_image_bytes: 32 << 20, max_bytes: 224 << 20, max_images: 34)
    XCTAssertEqual(kirino_video_budget_create(&limits, &pointer), KIRINO_OK)
    budget = try XCTUnwrap(pointer)
    var source = native.source
    var config = KirinoAppleWorkerConfig()
    config.video_budget = budget
    config.deinterlace = deinterlace.native
    if let seek {
      config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      config.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
      config.seek_target.media_time = KirinoTime(
        value: seek.value, timescale: seek.timescale, epoch: 0, valid: true)
      config.seek_preroll_milliseconds = 2000
    }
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
    kirino_video_budget_release(budget)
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
          VideoOutputRecord(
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
        sample, budget, 32 * 1024 * 1024, &copy, &bytes)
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
  var videoProcessing: KirinoAppleVideoProcessing {
    var statistics = KirinoApplePlaybackStatistics()
    _ = kirino_apple_worker_playback_statistics(worker, &statistics, nil, 0)
    return statistics.video_processing
  }
  func releasePressure() { pressureCopies.removeAll() }
  func releaseOnePressureImage() { pressureCopies.removeLast() }
  func drain(maxSteps: Int = 8192) throws {
    for _ in 0..<maxSteps {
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

final class NativeVideoOutputTests: XCTestCase, @unchecked Sendable {
  func testInverseTelecineKeepsAudioAndTrimsRestoredPicturesAtSeek() async throws {
    let baseline = try await NativeOutputDriver("telecine")
    try baseline.drain()
    let target = CMTime(value: 2500, timescale: 1000)
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      let mode = DeinterlaceMode(algorithm, inverseTelecine: true)
      let full = try await NativeOutputDriver("telecine", deinterlace: mode)
      try full.drain()
      XCTAssertEqual(full.records.filter { !$0.video }, baseline.records.filter { !$0.video })
      let video = full.records.filter(\.video)
      let sought = try await NativeOutputDriver("telecine", deinterlace: mode, seek: target)
      try sought.drain()
      let first = try XCTUnwrap(sought.records.first(where: \.video))
      XCTAssertLessThanOrEqual(first.pts, target)
      XCTAssertGreaterThan(CMTimeAdd(first.pts, first.duration), target)
      XCTAssertEqual(first.duration, CMTime(value: 1001, timescale: 24000))
      XCTAssertEqual(first.index, 0)
      let original = try XCTUnwrap(video.first { $0.pts == first.pts })
      XCTAssertEqual(first.offset, original.offset)
      XCTAssertTrue(sought.view.video_drained && sought.view.audio_drained)
    }
  }

  func testInverseTelecineRetriesTheSamePictureWhenOutputStorageIsFull() async throws {
    let mode = DeinterlaceMode(.bwdif, inverseTelecine: true)
    let baseline = try await NativeOutputDriver("telecine", deinterlace: mode)
    try baseline.drain()
    let driver = try await NativeOutputDriver("telecine", deinterlace: mode)
    var held: CMSampleBuffer?
    for _ in 0..<512 {
      try driver.step { sample in
        if CMSampleBufferGetDuration(sample) == CMTime(value: 1001, timescale: 24000),
          driver.view.pending_video_input, driver.view.video_packet_count == 0
        {
          held = sample
          try driver.holdCapacity(using: sample)
        }
      }
      if held != nil { break }
    }
    XCTAssertNotNil(held)
    let bytes = driver.view.input_bytes
    try withExtendedLifetime(held) {
      for _ in 0..<3 {
        try driver.step(audio: false)
        XCTAssertFalse(driver.view.did_work)
        XCTAssertTrue(driver.view.pending_video_input)
        XCTAssertEqual(driver.view.video_packet_count, 0)
        XCTAssertEqual(driver.view.input_bytes, bytes)
      }
    }
    held = nil
    driver.releasePressure()
    try driver.drain()
    XCTAssertEqual(driver.records.filter(\.video), baseline.records.filter(\.video))
    XCTAssertEqual(driver.records.filter { !$0.video }, baseline.records.filter { !$0.video })
  }

  func testBWDIFReleasesInputsOutsideTheInterpolationWindow() async throws {
    // The fixture has 60 pictures, more than the driver's 34 image slots.
    let driver = try await NativeOutputDriver(
      "audio-delivery-interlaced", deinterlace: .init(.bwdif))
    try driver.drain(maxSteps: 512)
    let video = driver.records.filter(\.video)
    XCTAssertEqual(Set(video.map(\.frame)).count, 60)
    XCTAssertEqual(video.count, 120)
  }

  func testBWDIFCachesAtMostThreePlanarInputs() async throws {
    let driver = try await NativeOutputDriver(
      "audio-delivery-interlaced", deinterlace: .init(.bwdif))
    try driver.drain(maxSteps: 512)
    XCTAssertEqual(driver.usage.cache_images, 3)
    // Three packed 4:2:0 inputs including allocation padding, without the converter's NV12 pool.
    XCTAssertGreaterThanOrEqual(driver.usage.cache_bytes, 3 * 320 * 240 * 3 / 2)
    XCTAssertLessThan(driver.usage.cache_bytes, 3 * 256 * 1024)
  }

  func testProgressiveFormatTransitionBypassesTheExistingSmallKDAllowance() async throws {
    let driver = try await NativeOutputDriver(
      "t06-progressive-transition", maxKDBytes: 1024 * 1024)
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
    let driver = try await NativeOutputDriver("t07-progressive-in-interlaced")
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
  func testProgressiveAndDeinterlacedOffersKeepSourceDimensions() async throws {
    for fixture in ["avc-stereo", "audio-delivery-interlaced"] {
      let driver = try await NativeOutputDriver(fixture)
      try driver.drain()
      let frames = driver.records.filter(\.video)
      XCTAssertFalse(frames.isEmpty)
      XCTAssertTrue(frames.allSatisfy { $0.width == 320 && $0.height == 240 })
    }
  }
  func testBlockedKDOfferResumesWithoutLosingAField() async throws {
    try await checkBlockedKDOffer(.init(.yadif))
    try await checkBlockedKDOffer(.init(.bwdif))
  }
  private func checkBlockedKDOffer(_ mode: DeinterlaceMode) async throws {
    let baseline = try await NativeOutputDriver("audio-delivery-interlaced", deinterlace: mode)
    try baseline.drain()
    let blocked = try await NativeOutputDriver("audio-delivery-interlaced", deinterlace: mode)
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
    // A blocked conversion must first feed the next input to the deinterlacer.
    // The next field may be returned by a later step, without any audio demand.
    for _ in 0..<64 {
      try blocked.step(audio: false)
      XCTAssertTrue(blocked.view.did_work)
      if blocked.view.video.available { break }
    }
    XCTAssertEqual(
      blocked.records.filter(\.video), Array(baseline.records.filter(\.video).prefix(oldCount + 1)))
    try blocked.drain()
    XCTAssertEqual(blocked.records.filter(\.video), baseline.records.filter(\.video))
    XCTAssertEqual(blocked.records.filter { !$0.video }, baseline.records.filter { !$0.video })
  }
  func testVideoResetRetiresOldPendingAndPreservesAudio() async throws {
    let baseline = try await NativeOutputDriver("audio-delivery-interlaced")
    try baseline.drain()
    XCTAssertFalse(baseline.records.filter { !$0.video }.isEmpty)
    let driver = try await NativeOutputDriver("audio-delivery-interlaced")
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
    let baseline = try await NativeOutputDriver("avc-stereo")
    try baseline.drain()
    let driver = try await NativeOutputDriver("avc-stereo")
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
    let baseline = try await NativeOutputDriver("group3-images")
    try baseline.drain()
    let reference = baseline.records.filter(\.video).map(\.pts)
    let driver = try await NativeOutputDriver("group3-images", packetCount: 16)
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
    XCTAssertEqual(driver.records[recovered...].filter(\.video).count, 0)
    XCTAssertEqual(driver.videoProcessing, KIRINO_APPLE_VIDEO_PROCESSING_NONE)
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
  func testDisabledVideoDoesNotAllocateVideoImages() async throws {
    let driver = try await NativeOutputDriver("avc-stereo")
    try driver.disableVideo()
    try driver.drain()
    XCTAssertFalse(driver.records.isEmpty)
    XCTAssertTrue(driver.records.allSatisfy { !$0.video })
    XCTAssertEqual(driver.usage.images, 0)
    XCTAssertEqual(driver.usage.cache_bytes, 0)
  }
  func testAudioOnlyDoesNotAllocateVideoImages() async throws {
    let driver = try await NativeOutputDriver("p3-audio-only")
    try driver.drain()
    XCTAssertFalse(driver.records.isEmpty)
    XCTAssertTrue(driver.records.allSatisfy { !$0.video })
    XCTAssertEqual(driver.usage.images, 0)
    XCTAssertEqual(driver.usage.cache_bytes, 0)
  }
}
