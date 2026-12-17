// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct NativeVideo {
  let pts, end: CMTime
  let frame: UInt64
  let index: UInt8
  let evenLines, oddLines: Data
}
@OutputActor private final class VideoDurations {
  var values: [CMTime] = []
}

final class DeinterlaceModeTests: XCTestCase, @unchecked Sendable {
  private func fixture(_ name: String) -> URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/\(name).ts")
  }

  private func open(_ name: String, _ mode: KirinoAppleDeinterlace) async throws
    -> (KirinoStatus, OpaquePointer?, NativeInput)
  {
    let driver = FileInput(url: fixture(name))
    _ = try await driver.open()
    let input = try NativeInput(driver)
    var source = input.source
    var config = KirinoAppleWorkerConfig()
    config.deinterlace = mode
    var worker: OpaquePointer?
    let status = openTestMediaWorker(&source, &config, &worker)
    return (status, worker, input)
  }

  private enum PixelReadError: Error { case lock(CVReturn) }

  private func luma(_ sample: CMSampleBuffer) throws -> (Data, Data) {
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    let status = CVPixelBufferLockBaseAddress(pixel, .readOnly)
    guard status == kCVReturnSuccess else { throw PixelReadError.lock(status) }
    defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
    let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, 0))
      .assumingMemoryBound(to: UInt8.self)
    let stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0)
    var rows = [Data(), Data()]
    for row in 0..<CVPixelBufferGetHeightOfPlane(pixel, 0) {
      rows[row % 2].append(base + row * stride, count: CVPixelBufferGetWidthOfPlane(pixel, 0))
    }
    return (rows[0], rows[1])
  }

  private func videos(_ name: String, _ mode: KirinoAppleDeinterlace) async throws -> [NativeVideo]
  {
    let (status, raw, input) = try await open(name, mode)
    defer { withExtendedLifetime(input) {} }
    XCTAssertEqual(status, KIRINO_OK)
    let worker = try XCTUnwrap(raw)
    defer { kirino_apple_worker_destroy(worker) }
    var result: [NativeVideo] = []
    for _ in 0..<10000 {
      var media: OpaquePointer?
      let status = receiveNextNativeMedia(worker, &media)
      if let media {
        defer { kirino_apple_media_release(media) }
        let view = try XCTUnwrap(kirino_apple_media_view(media)).pointee
        if view.kind == KIRINO_MEDIA_VIDEO {
          let sample = try XCTUnwrap(kirino_apple_media_sample(media))
          let pts = CMSampleBufferGetPresentationTimeStamp(sample)
          let (even, odd) = try luma(sample)
          result.append(
            NativeVideo(
              pts: pts, end: CMTimeAdd(pts, CMSampleBufferGetDuration(sample)),
              frame: view.video_frame_serial, index: view.video_output_index,
              evenLines: even, oddLines: odd))
        }
      }
      if status == KIRINO_END { return result }
      guard status == KIRINO_OK else {
        XCTFail("\(name) status \(status)")
        return result
      }
    }
    XCTFail("\(name) did not end")
    return result
  }

  private func checkOneOutputPerDecodedFrame(_ name: String) async throws {
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      try await compareOutputs(name, algorithm: algorithm)
    }
  }

  private func compareOutputs(_ name: String, algorithm: DeinterlaceMode.Algorithm) async throws {
    let fields = try await videos(name, DeinterlaceMode(algorithm).native)
    let frames = try await videos(name, DeinterlaceMode(algorithm, output: .perFrame).native)
    let decoded = Dictionary(grouping: fields, by: \.frame).values
      .map { $0.sorted { $0.index < $1.index } }
      .sorted { CMTimeCompare($0[0].pts, $1[0].pts) < 0 }
    XCTAssertTrue(decoded.contains { $0.map(\.index) == [1, 2] })
    XCTAssertTrue(decoded.allSatisfy { [[0], [1, 2]].contains($0.map(\.index)) })
    XCTAssertEqual(Set(frames.map(\.frame)).count, frames.count)
    XCTAssertEqual(frames.map(\.index), decoded.map { $0[0].index })
    XCTAssertEqual(frames.map(\.pts), decoded.map { $0[0].pts })
    for (frame, pair) in zip(frames, decoded) {
      XCTAssertEqual(frame.evenLines, pair[0].evenLines)
      XCTAssertEqual(frame.oddLines, pair[0].oddLines)
    }
    XCTAssertEqual(frames.map(\.end), decoded.map { $0[$0.count - 1].end })
  }

  func testPerFrameEmitsOneFullIntervalPerInterlacedFrame() async throws {
    try await checkOneOutputPerDecodedFrame("p3-interlaced")
  }

  func testPerFrameKeepsProgressivePicturesInInterlacedVideo() async throws {
    try await checkOneOutputPerDecodedFrame("t07-progressive-in-interlaced")
  }

  func testSelectionChangesOnlyInterpolatedLinesAndPreservesTiming() async throws {
    // The moving test pattern is encoded top field first.
    let yadif = try await videos("p3-interlaced", DeinterlaceMode().native)
    let bwdif = try await videos("p3-interlaced", DeinterlaceMode(.bwdif).native)
    XCTAssertEqual(yadif.map(\.pts), bwdif.map(\.pts))
    XCTAssertEqual(yadif.map(\.end), bwdif.map(\.end))
    XCTAssertEqual(yadif.map(\.index), bwdif.map(\.index))
    XCTAssertEqual(yadif.map(\.frame), bwdif.map(\.frame))
    var distinct = false
    for (a, b) in zip(yadif, bwdif) {
      if a.index == 1 {
        XCTAssertEqual(a.evenLines, b.evenLines)
        distinct = distinct || a.oddLines != b.oddLines
      } else {
        XCTAssertEqual(a.index, 2)
        XCTAssertEqual(a.oddLines, b.oddLines)
        distinct = distinct || a.evenLines != b.evenLines
      }
    }
    XCTAssertTrue(distinct)
  }

  func testAlgorithmIsIndependentOfOutputRate() {
    XCTAssertEqual(DeinterlaceMode(), DeinterlaceMode(.yadif, output: .perField))
    XCTAssertEqual(KirinoAppleDeinterlace().algorithm, KIRINO_APPLE_DEINTERLACE_YADIF)
    for output in DeinterlaceMode.Output.allCases {
      let mode = DeinterlaceMode(.bwdif, output: output).native
      XCTAssertEqual(mode.algorithm, KIRINO_APPLE_DEINTERLACE_BWDIF)
      XCTAssertEqual(mode.output, DeinterlaceMode(.yadif, output: output).native.output)
    }
  }

  func testUnknownNativeModeFailsOpen() async throws {
    let unknown = [
      KirinoAppleDeinterlace(
        algorithm: KirinoAppleDeinterlaceAlgorithm(rawValue: 9),
        output: KIRINO_APPLE_DEINTERLACE_PER_FIELD),
      KirinoAppleDeinterlace(
        algorithm: KIRINO_APPLE_DEINTERLACE_YADIF,
        output: KirinoAppleDeinterlaceOutput(rawValue: 7)),
    ]
    for mode in unknown {
      let (status, worker, input) = try await open("p3-interlaced", mode)
      if let worker { kirino_apple_worker_destroy(worker) }
      withExtendedLifetime(input) {}
      XCTAssertEqual(status, KIRINO_INVALID_DATA)
      XCTAssertNil(worker)
    }
  }

  func testEveryModeOpensANativeWorker() async throws {
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for output in DeinterlaceMode.Output.allCases {
        let (status, worker, input) = try await open(
          "p3-interlaced", DeinterlaceMode(algorithm, output: output).native)
        if let worker { kirino_apple_worker_destroy(worker) }
        withExtendedLifetime(input) {}
        XCTAssertEqual(status, KIRINO_OK, "\(algorithm) \(output)")
      }
    }
  }

  @OutputActor func testSessionModeAppliesAcrossRecordingSeek() async throws {
    let cases: [(DeinterlaceMode.Output, CMTime)] = [
      (.perField, CMTime(value: 1001, timescale: 60000)),
      (.perFrame, CMTime(value: 1001, timescale: 30000)),
    ]
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for (output, frameDuration) in cases {
        let backend = FakeOutput()
        backend.autoComplete = true
        let durations = VideoDurations()
        backend.onVideoSample = { [weak backend] sample in
          backend?.displayedSample = sample
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
          durations.values.append(CMSampleBufferGetDuration(sample))
        }
        let mode = DeinterlaceMode(algorithm, output: output)
        let session = PlaybackSession(
          output: AppleOutput(backend: backend),
          workerFactory: { MediaWorker(deinterlace: mode) })
        _ = try await session.prepare(
          PlaybackSourceContext(.file(fixture("audio-delivery-interlaced"))))
        try await session.play()
        await waitForVideo(durations, after: 0)
        await session.pause()
        let beforeSeek = durations.values.count
        _ = try await session.seek(
          toElapsed: PlaybackTime(value: 1000, timescale: 1000), mode: .exact)
        await waitForVideo(durations, after: beforeSeek)
        await session.stop()
        XCTAssertGreaterThan(beforeSeek, 0, "\(algorithm) \(output)")
        XCTAssertGreaterThan(
          durations.values.count, beforeSeek, "\(algorithm) \(output) after seek")
        XCTAssertTrue(
          durations.values.allSatisfy { CMTimeCompare($0, frameDuration) == 0 },
          "\(algorithm) \(output) \(durations.values.prefix(4))")
      }
    }
  }

  @OutputActor private func waitForVideo(_ durations: VideoDurations, after count: Int) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while durations.values.count <= count, ContinuousClock.now < deadline { await Task.yield() }
  }
}
