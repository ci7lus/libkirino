// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct NativeVideo {
  let pts, end: CMTime
  let frame: UInt64
  let index: UInt8
}

final class DeinterlaceModeTests: XCTestCase, @unchecked Sendable {
  private let perField = KirinoAppleDeinterlace()
  private let perFrame = KirinoAppleDeinterlace(
    algorithm: KIRINO_APPLE_DEINTERLACE_YADIF, output: KIRINO_APPLE_DEINTERLACE_PER_FRAME)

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
          result.append(
            NativeVideo(
              pts: pts, end: CMTimeAdd(pts, CMSampleBufferGetDuration(sample)),
              frame: view.video_frame_serial, index: view.video_output_index))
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
    let fields = try await videos(name, perField)
    let frames = try await videos(name, perFrame)
    let decoded = Dictionary(grouping: fields, by: \.frame).values
      .map { $0.sorted { $0.index < $1.index } }
      .sorted { CMTimeCompare($0[0].pts, $1[0].pts) < 0 }
    XCTAssertTrue(decoded.contains { $0.map(\.index) == [1, 2] })
    XCTAssertTrue(decoded.allSatisfy { [[0], [1, 2]].contains($0.map(\.index)) })
    XCTAssertEqual(Set(frames.map(\.frame)).count, frames.count)
    XCTAssertEqual(frames.map(\.index), decoded.map { $0[0].index })
    XCTAssertEqual(frames.map(\.pts), decoded.map { $0[0].pts })
    XCTAssertEqual(frames.map(\.end), decoded.map { $0[$0.count - 1].end })
  }

  func testPerFrameEmitsOneFullIntervalPerInterlacedFrame() async throws {
    try await checkOneOutputPerDecodedFrame("p3-interlaced")
  }

  func testPerFrameKeepsProgressivePicturesInInterlacedVideo() async throws {
    try await checkOneOutputPerDecodedFrame("t07-progressive-in-interlaced")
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
}
