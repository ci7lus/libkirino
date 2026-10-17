// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CryptoKit
import Foundation
import XCTest

@testable import KirinoPlayer

final class PlaybackAcceptanceTests: XCTestCase, @unchecked Sendable {
  private struct Case: Decodable {
    let id: String
    let file: String
    let size: Int
    let sha256: String
    let progressAfterSeconds: Double?
  }
  private struct Manifest: Decodable { let cases: [Case] }
  private struct Frame: Codable {
    let kind: String
    let pts: Double
    let epoch: UInt64
    let format: UInt64
    let track: Int32
    let width: Int32
    let channels: UInt32
  }
  private struct Observation: Codable {
    var frames: [Frame] = []
    var diagnostics: [Int32] = []
    var ended = false
    var failure: String?
    var catalogs: [[Int32]] = []
    var codecs: [[String]] = []
  }
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private func entry(_ id: String) throws -> Case {
    let decoder = JSONDecoder()
    decoder.keyDecodingStrategy = .convertFromSnakeCase
    let manifest = try decoder.decode(
      Manifest.self,
      from: Data(contentsOf: root.appendingPathComponent(".local/acceptance/manifest.json")))
    return try XCTUnwrap(manifest.cases.first { $0.id == id })
  }
  private func collect(_ id: String) async throws -> Observation {
    let entry = try entry(id)
    let file = root.appendingPathComponent(".local/acceptance/\(entry.file)")
    let bytes = try Data(contentsOf: file, options: [.mappedIfSafe])
    inputAssertEqual(bytes.count, entry.size)
    inputAssertEqual(
      SHA256.hash(data: bytes).map { String(format: "%02x", $0) }.joined(), entry.sha256)
    let worker = MediaWorker()
    defer { worker.cancel() }
    let deadline = Task {
      try? await Task.sleep(for: .seconds(10))
      if !Task.isCancelled { worker.cancel() }
    }
    defer { deadline.cancel() }
    var result = Observation()
    worker.start(source: .file(file), serviceID: nil, generation: 1)
    for await event in worker.events {
      switch event {
      case .catalog(let catalog, _):
        result.catalogs.append(catalog.tracks.map(\.id))
        result.codecs.append(catalog.tracks.map { String(describing: $0.codec) })
      case .media(let media, let generation):
        inputAssertEqual(generation, 1)
        let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(media.sample))
        let dimensions =
          media.kind == .video ? CMVideoFormatDescriptionGetDimensions(format) : CMVideoDimensions()
        let channels =
          media.kind == .audio
          ? CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame
            ?? 0 : 0
        result.frames.append(
          Frame(
            kind: media.kind == .video ? "video" : "audio",
            pts: CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(media.sample)),
            epoch: media.nativeEpoch, format: media.formatID, track: media.trackID,
            width: dimensions.width, channels: channels))
      case .diagnostic(let diagnostic, _): result.diagnostics.append(diagnostic.code)
      case .failed(let failure, _): result.failure = String(describing: failure)
      case .ended: result.ended = true
      default: break
      }
      worker.events.acknowledge()
      if result.ended || result.failure != nil || result.frames.count >= 4096 { break }
    }
    worker.cancel()
    await worker.join()
    let directory = root.appendingPathComponent(".local/reports/p6-cases")
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(result).write(to: directory.appendingPathComponent("\(id).json"))
    XCTAssertNil(result.failure, "\(id) failed")
    XCTAssertTrue(result.ended, "\(id) did not reach finite EOF within bounds")
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" }.count, 0, id)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "audio" }.count, 0, id)
    return result
  }

  func testDamagedPacketPESAACAndTailContinue() async throws {
    for id in [
      "baseline", "packet_loss", "pes_damage", "aac_damage", "byte_loss", "truncated_tail",
      "caption_si_crc",
    ] {
      let result = try await collect(id)
      let after = try entry(id).progressAfterSeconds ?? 3
      for kind in ["video", "audio"] {
        XCTAssertGreaterThan(
          result.frames.filter { $0.kind == kind && $0.pts > after }.count, 0,
          "\(id) \(kind) did not recover")
      }
      if id == "caption_si_crc" {
        XCTAssertTrue(result.diagnostics.contains(5), "caption error was not reported locally")
      }
    }
  }

  func testResolutionChangeDrainsAndResetsKD() async throws {
    let result = try await collect("resolution")
    XCTAssertGreaterThan(result.frames.filter { $0.width == 320 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.width == 640 && $0.pts > 2.25 }.count, 0)
  }

  func testPMTChangeSelectsNewNativePIDs() async throws {
    let result = try await collect("pmt")
    for id: Int32 in [0x200, 0x201] {
      XCTAssertGreaterThan(
        result.frames.filter { $0.track == id && $0.pts > 2.25 }.count, 0, "PMT PID \(id) lost")
    }
    XCTAssertTrue(
      result.catalogs.contains { $0.contains(0x200) && $0.contains(0x201) },
      "replacement catalog was not published")
    XCTAssertGreaterThan(result.catalogs.count, 1, "catalog change was not delivered after prepare")
  }

  func testPMTCodecChangeWithSamePIDReplacesDecoder() async throws {
    let result = try await collect("pmt_codec")
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts < 1.5 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts > 2.5 }.count, 0)
    XCTAssertTrue(
      result.codecs.contains { $0.contains("h264") }, "replacement codec catalog missing")
  }

  @MainActor func testSessionDiscontinuityAdvancesAllOutputEpochs() async throws {
    let backend = FakeOutput()
    backend.autoComplete = true
    let output = AppleOutput(backend: backend)
    let worker = MediaWorker()
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(
      .file(root.appendingPathComponent(".local/acceptance/pts_backward.ts")))
    let initialEpoch = await session.epoch
    try await session.play()
    let finished = expectation(description: "worker crosses discontinuity and reaches finite EOF")
    let joining = Task {
      await worker.join()
      finished.fulfill()
    }
    await fulfillment(of: [finished], timeout: 2)
    let epoch = await session.epoch
    XCTAssertGreaterThan(epoch, initialEpoch)
    inputAssertEqual(output.videoEpoch, epoch)
    inputAssertEqual(output.audioEpoch, epoch)
    let delivered = await session.deliveredVideoFrames
    XCTAssertGreaterThan(delivered, 0)
    await session.stop()
    await joining.value
  }

  func testAudioLayoutChangeKeepsVideoAndSurround() async throws {
    let result = try await collect("audio_layout")
    XCTAssertGreaterThan(result.frames.filter { $0.channels == 1 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.channels == 6 && $0.pts > 2.25 }.count, 0)
    XCTAssertGreaterThan(result.frames.filter { $0.kind == "video" && $0.pts > 2.25 }.count, 0)
  }

  func testWrapBackwardDiscontinuityAndForwardGapRemainDistinct() async throws {
    let wrap = try await collect("pts_wrap")
    for kind in ["video", "audio"] {
      let frames = wrap.frames.filter { $0.kind == kind }
      let times = frames.map(\.pts)
      XCTAssertGreaterThan((times.max() ?? 0) - (times.min() ?? 0), 3)
      XCTAssertLessThan((times.max() ?? 0) - (times.min() ?? 0), 5)
      inputAssertEqual(Set(frames.map(\.epoch)).count, 1)
    }
    let backward = try await collect("pts_backward")
    XCTAssertGreaterThan(
      Set(backward.frames.map(\.epoch)).count, 1,
      "backward timestamp reset needs a new native epoch")
    for kind in ["video", "audio"] {
      XCTAssertGreaterThan(backward.frames.filter { $0.kind == kind && $0.epoch > 0 }.count, 0)
    }
    let gap = try await collect("pts_gap")
    for kind in ["video", "audio"] {
      let frames = gap.frames.filter { $0.kind == kind }
      let differences = zip(frames, frames.dropFirst()).map { $1.pts - $0.pts }
      XCTAssertGreaterThan(differences.max() ?? 0, 1.9, "source PTS gap was compacted")
      inputAssertEqual(Set(frames.map(\.epoch)).count, 1)
    }
  }
}
