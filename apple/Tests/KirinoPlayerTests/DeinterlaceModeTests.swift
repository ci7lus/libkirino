// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct NativeVideo: Equatable {
  let pts, end: CMTime
  let frame: UInt64
  let index: UInt8
  let evenLines, oddLines: Data
  let hasClock: Bool
  let processing: KirinoAppleVideoProcessing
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
          var proof: OpaquePointer?
          XCTAssertEqual(kirino_apple_media_detach_clock_proof(media, &proof), KIRINO_OK)
          if let proof { kirino_owned_clock_proof_release(proof) }
          result.append(
            NativeVideo(
              pts: pts, end: CMTimeAdd(pts, CMSampleBufferGetDuration(sample)),
              frame: view.video_frame_serial, index: view.video_output_index,
              evenLines: even, oddLines: odd, hasClock: proof != nil,
              processing: view.video_processing))
          var statistics = KirinoApplePlaybackStatistics()
          _ = kirino_apple_worker_playback_statistics(worker, &statistics, nil, 0)
          XCTAssertEqual(statistics.video_processing, view.video_processing)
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

  func testInverseTelecineRestoresOnlyCompleteLockedCycles() async throws {
    XCTAssertFalse(DeinterlaceMode().inverseTelecine)
    XCTAssertFalse(KirinoAppleDeinterlace().inverse_telecine)
    let filmDuration = CMTime(value: 1001, timescale: 24000)
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for output in DeinterlaceMode.Output.allCases {
        let plain = DeinterlaceMode(algorithm, output: output)
        let mode = DeinterlaceMode(algorithm, output: output, inverseTelecine: true)
        XCTAssertTrue(mode.native.inverse_telecine)
        let reference = try await videos("telecine", plain.native)
        let frames = try await videos("telecine", mode.native)
        let rate = output == .perField ? 2 : 1
        XCTAssertEqual(reference.count, 94 * rate)
        XCTAssertEqual(frames.count, 9 * rate + 68)
        XCTAssertEqual(frames.first?.pts, reference.first?.pts)
        XCTAssertEqual(frames.last?.end, reference.last?.end)
        XCTAssertEqual(frames.filter { $0.index == 0 }.count, 68)
        for (a, b) in zip(frames, frames.dropFirst()) {
          XCTAssertEqual(a.end, b.pts)
        }
        let restored = frames.filter { $0.index == 0 }
        XCTAssertEqual(
          Set(restored.map(\.processing)), [KIRINO_APPLE_VIDEO_PROCESSING_INVERSE_TELECINE])
        XCTAssertEqual(
          Set((reference + frames.filter { $0.index != 0 }).map(\.processing)),
          [KIRINO_APPLE_VIDEO_PROCESSING_DEINTERLACED])
        XCTAssertGreaterThan(reference.filter(\.hasClock).count, 0)
        XCTAssertEqual(restored.filter(\.hasClock).count, restored.count)
        for (n, frame) in restored.enumerated() {
          XCTAssertEqual(CMTimeSubtract(frame.end, frame.pts), filmDuration)
          XCTAssertEqual(frame.frame, UInt64(6 + (n / 4) * 5 + [0, 1, 2, 4][n % 4]))
        }
        // Even and odd lines come from their actual source fields, including
        // the one reconstructed picture that spans two decoded inputs.
        if output == .perField {
          for (n, frame) in restored.enumerated() {
            let i = (Int(frame.frame) - 1) * 2
            XCTAssertEqual(frame.evenLines, reference[i + (n % 4 == 2 ? 2 : 0)].evenLines)
            XCTAssertEqual(frame.oddLines, reference[i + 1].oddLines)
          }
        }
      }
    }
  }

  func testBWDIFInterpolatesSingleFrameAfterFilm() async throws {
    let source = try await videos("telecine-tail", DeinterlaceMode(.bwdif).native)
    let first = try XCTUnwrap(source.dropLast().last)
    let second = try XCTUnwrap(source.last)
    for output in DeinterlaceMode.Output.allCases {
      let mode = DeinterlaceMode(.bwdif, output: output, inverseTelecine: true)
      let frames = try await videos("telecine-tail", mode.native)
      let tail = frames.suffix(output == .perField ? 2 : 1)
      let film = try XCTUnwrap(frames.dropLast(tail.count).last)
      let image = try XCTUnwrap(tail.first)
      XCTAssertEqual(film.index, 0)
      XCTAssertEqual(film.end, image.pts)
      XCTAssertEqual(image.pts, first.pts)
      XCTAssertEqual(tail.last?.end, second.end)
      XCTAssertEqual(image.index, 1)
      XCTAssertEqual(image.evenLines, first.evenLines)
      XCTAssertNotEqual(image.oddLines, second.oddLines)
      if output == .perField {
        XCTAssertEqual(tail.last?.index, 2)
        XCTAssertEqual(tail.last?.oddLines, second.oddLines)
      }
    }
  }

  func testProgressivePicturesAfterFilmRestoreInterpolationHistory() async throws {
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for output in DeinterlaceMode.Output.allCases {
        let plain = DeinterlaceMode(algorithm, output: output)
        let mode = DeinterlaceMode(algorithm, output: output, inverseTelecine: true)
        let reference = try await videos("telecine-transition", plain.native)
        let frames = try await videos("telecine-transition", mode.native)
        // Last restored picture, four progressive pictures, then interlaced video.
        XCTAssertEqual(frames.last { $0.frame == 20 }?.index, 0)
        XCTAssertEqual(frames.filter { (21...24).contains($0.frame) }.map(\.index), [0, 0, 0, 0])
        XCTAssertEqual(frames.first { $0.frame == 25 }?.index, 1)
        XCTAssertEqual(
          (20...25).map { n in frames.last { $0.frame == n }?.processing },
          [KIRINO_APPLE_VIDEO_PROCESSING_INVERSE_TELECINE]
            + Array(repeating: KIRINO_APPLE_VIDEO_PROCESSING_PROGRESSIVE, count: 4)
            + [KIRINO_APPLE_VIDEO_PROCESSING_DEINTERLACED])
        let tail = frames.filter { $0.frame >= 21 }
        let expected = reference.filter { $0.frame >= 21 }
        XCTAssertEqual(tail.count, expected.count)
        for (image, original) in zip(tail, expected) {
          XCTAssertEqual(image, original, "\(algorithm) \(output), frame \(image.frame)")
        }
      }
    }
  }

  func testInverseTelecineLeavesNonFilmOutputUnchanged() async throws {
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for output in DeinterlaceMode.Output.allCases {
        for name in ["audio-delivery-interlaced", "t07-progressive-in-interlaced"] {
          let reference = try await videos(name, DeinterlaceMode(algorithm, output: output).native)
          let mode = DeinterlaceMode(algorithm, output: output, inverseTelecine: true)
          let actual = try await videos(name, mode.native)
          XCTAssertEqual(actual, reference, "\(algorithm) \(output) \(name)")
        }
      }
    }
  }

  func testUnknownNativeModeFailsOpen() async throws {
    let unknown = [
      KirinoAppleDeinterlace(
        algorithm: KirinoAppleDeinterlaceAlgorithm(rawValue: 9),
        output: KIRINO_APPLE_DEINTERLACE_PER_FIELD, inverse_telecine: false),
      KirinoAppleDeinterlace(
        algorithm: KIRINO_APPLE_DEINTERLACE_YADIF,
        output: KirinoAppleDeinterlaceOutput(rawValue: 7), inverse_telecine: true),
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
    let cases: [(DeinterlaceMode.Output, Bool, CMTime)] = [
      (.perField, false, CMTime(value: 1001, timescale: 60000)),
      (.perFrame, false, CMTime(value: 1001, timescale: 30000)),
      (.perField, true, CMTime(value: 1001, timescale: 24000)),
    ]
    for algorithm in DeinterlaceMode.Algorithm.allCases {
      for (output, inverseTelecine, frameDuration) in cases {
        let backend = FakeOutput()
        backend.autoComplete = true
        let durations = VideoDurations()
        backend.onVideoSample = { [weak backend] sample in
          backend?.displayedSample = sample
          backend?.currentTime = CMSampleBufferGetPresentationTimeStamp(sample)
          durations.values.append(CMSampleBufferGetDuration(sample))
        }
        let mode = DeinterlaceMode(algorithm, output: output, inverseTelecine: inverseTelecine)
        let session = PlaybackSession(
          output: AppleOutput(backend: backend),
          workerFactory: { MediaWorker(deinterlace: mode) })
        let name = inverseTelecine ? "telecine" : "audio-delivery-interlaced"
        _ = try await session.prepare(PlaybackSourceContext(.file(fixture(name))))
        try await session.play()
        await waitForVideo(durations, matching: frameDuration, after: 0)
        await session.pause()
        let beforeSeek = durations.values.count
        _ = try await session.seek(
          toElapsed: PlaybackTime(value: 1000, timescale: 1000), mode: .exact)
        await waitForVideo(durations, matching: frameDuration, after: beforeSeek)
        await session.stop()
        XCTAssertTrue(durations.values.prefix(beforeSeek).contains(frameDuration), "\(mode)")
        XCTAssertTrue(
          durations.values.dropFirst(beforeSeek).contains(frameDuration), "\(mode) after seek")
        if !inverseTelecine {
          XCTAssertTrue(
            durations.values.allSatisfy { CMTimeCompare($0, frameDuration) == 0 },
            "\(algorithm) \(output) \(durations.values.prefix(4))")
        }
      }
    }
  }

  @OutputActor private func waitForVideo(
    _ durations: VideoDurations, matching duration: CMTime, after count: Int
  ) async {
    let deadline = ContinuousClock.now + .seconds(3)
    while !durations.values.dropFirst(count).contains(duration), ContinuousClock.now < deadline {
      await Task.yield()
    }
  }
}
