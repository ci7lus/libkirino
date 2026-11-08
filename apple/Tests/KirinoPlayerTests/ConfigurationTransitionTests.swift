// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// Programme boundaries that change only configuration keep media flowing.
/// The recordings are local fixtures that are not distributed.
final class ConfigurationTransitionTests: XCTestCase, @unchecked Sendable {
  static func fixture(_ name: String) -> URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/\(name)")
  }

  struct Sample {
    let epoch: UInt64
    let time: CMTime
    let track: PlaybackTrackID
    let channels: UInt32
  }
  struct Played {
    var video: [Sample] = []
    var audio: [Sample] = []
    var failure: PlaybackFailure?
  }

  /// Plays a finite input to its end.
  func play(_ url: URL, seek: RecordingSeekTarget? = nil) async throws -> Played {
    try XCTSkipUnless(
      FileManager.default.fileExists(atPath: url.path), "\(url.lastPathComponent) missing")
    let worker = MediaWorker()
    let selections = worker.events.consumeSelectionResults()
    let ended = expectation(description: "finite input ends")
    let consumer = Task {
      var played = Played()
      for await event in worker.events {
        switch event {
        case .media(let media, _):
          let time = CMSampleBufferGetPresentationTimeStamp(media.sample)
          let channels =
            CMSampleBufferGetFormatDescription(media.sample)
            .flatMap {
              CMAudioFormatDescriptionGetStreamBasicDescription($0)?.pointee.mChannelsPerFrame
            } ?? 0
          let sample = Sample(
            epoch: media.nativeEpoch, time: time, track: media.trackID, channels: channels)
          if media.kind == .video {
            played.video.append(sample)
          } else if media.kind == .audio {
            played.audio.append(sample)
          }
        case .failed(let failure, _, _, _):
          played.failure = failure
          ended.fulfill()
        case .ended:
          ended.fulfill()
        default:
          break
        }
        worker.events.acknowledgeUnstaged(event)
      }
      return played
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(url))), purpose: .prepare,
      service: .automatic, generation: 1, seek: seek)
    await fulfillment(of: [ended], timeout: 600)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    return await consumer.value
  }

  /// The largest step between consecutive presentation times within one epoch.
  static func largestGap(_ samples: [Sample]) -> Double {
    zip(samples, samples.dropFirst()).filter { $0.epoch == $1.epoch }
      .map { CMTimeGetSeconds(CMTimeSubtract($1.time, $0.time)) }.max() ?? 0
  }
  static func checkOrder(_ samples: [Sample], file: StaticString = #filePath, line: UInt = #line) {
    XCTAssertEqual(
      samples.map(\.epoch), samples.map(\.epoch).sorted(), "epochs only advance", file: file,
      line: line)
    for epoch in Set(samples.map(\.epoch)) {
      let times = samples.filter { $0.epoch == epoch }.map(\.time)
      XCTAssertEqual(times, times.sorted(), "presentation order", file: file, line: line)
    }
  }

  // CT-01: two audio assets become one.
  func testVideoAndAudioContinueAcrossConfigurationBoundary() async throws {
    let played = try await play(Self.fixture("bs4k-config-boundary.mmts"))
    XCTAssertNil(played.failure)
    XCTAssertEqual(Set(played.video.map(\.epoch)).count, 1, "the boundary keeps the native epoch")
    XCTAssertEqual(Set(played.audio.map(\.epoch)).count, 1)
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    // 59.94 Hz video: allow one missing picture, not a wait for the next
    // random-access unit. AAC frames at 48 kHz are 21.3 ms.
    XCTAssertLessThan(Self.largestGap(played.video), 0.04)
    XCTAssertLessThan(Self.largestGap(played.audio), 0.03)
  }

  // CT-01 with 64 KiB removed just after the boundary: a real loss. The
  // source time continues, so media read before the loss is kept.
  func testLossAfterTheBoundaryKeepsTheEpoch() async throws {
    let source = Self.fixture("bs4k-config-boundary.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: source.path), "fixture missing")
    var data = try Data(contentsOf: source)
    let cut = data.count * 11 / 20
    data.removeSubrange(cut..<(cut + 64 * 1024))
    let damaged = FileManager.default.temporaryDirectory.appendingPathComponent(
      "kirino-boundary-loss-\(UUID()).mmts")
    try data.write(to: damaged)
    defer { try? FileManager.default.removeItem(at: damaged) }
    let played = try await play(damaged)
    XCTAssertNil(played.failure)
    XCTAssertEqual(Set(played.video.map(\.epoch)).count, 1, "the loss keeps the native epoch")
    XCTAssertEqual(Set(played.audio.map(\.epoch)).count, 1)
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    let steps = zip(played.video, played.video.dropFirst()).map {
      CMTimeGetSeconds(CMTimeSubtract($1.time, $0.time))
    }
    let loss = try XCTUnwrap(steps.indices.max { steps[$0] < steps[$1] })
    XCTAssertGreaterThan(played.video.count - loss, 60, "video resumes after the loss")
    XCTAssertLessThan(steps[loss], 0.7, "video resumes at the next random access unit")
  }

  // The 8K recording lost video packets at three places. VideoToolbox fails
  // the damaged pictures; playback continues from the next random access
  // point instead of ending, on the same native epoch.
  func testDamagedHardwarePictureDoesNotEndPlayback() async throws {
    let played = try await play(Self.fixture("bs8k-multichannel.mmts"))
    XCTAssertNil(played.failure)
    Self.checkOrder(played.video)
    let times = played.video.map { CMTimeGetSeconds($0.time) }
    // The recording spans about 25 s; the first loss is near 6.5 s.
    XCTAssertGreaterThan((times.max() ?? 0) - (times.min() ?? 0), 20)
    XCTAssertEqual(Set(played.video.map(\.epoch)).count, 1, "the losses keep the native epoch")
    XCTAssertEqual(Set(played.audio.map(\.epoch)).count, 1)
    // A random access unit every 32 pictures at 59.94 Hz, plus its seven
    // leading pictures: at most about 0.67 s of video per damaged unit.
    XCTAssertLessThan(Self.largestGap(played.video), 0.7)
    // The audio itself lost one 85 ms span.
    XCTAssertLessThan(Self.largestGap(played.audio), 0.1)
  }

  // BS8K delivered as MPEG-TS carries HEVC video and 22.2-channel LATM
  // audio, besides AAC 5.1 and stereo. Both play to the end of the input.
  func testBS8KTransportStreamPlaysHEVCAndLATM() async throws {
    let played = try await play(Self.fixture("bs8k-mirakurun-ts.ts"))
    XCTAssertNil(played.failure)
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    let times = played.video.map { CMTimeGetSeconds($0.time) }
    // The recording spans about 21 s of media.
    XCTAssertGreaterThan((times.max() ?? 0) - (times.min() ?? 0), 15)
    XCTAssertEqual(
      Set(played.audio.map(\.channels)), [24], "the 22.2 LATM component is the main audio")
  }

  // A byte seek into the boundary uses the existing seek path.
  func testSeekIntoTheBoundaryResumes() async throws {
    let url = Self.fixture("bs4k-config-boundary.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "fixture missing")
    let size = try XCTUnwrap(
      (try FileManager.default.attributesOfItem(atPath: url.path)[.size] as? NSNumber)?.uint64Value)
    let played = try await play(url, seek: .byteOffset(size / 2))
    XCTAssertNil(played.failure)
    XCTAssertGreaterThan(played.video.count, 60)
    XCTAssertGreaterThan(played.audio.count, 60)
    Self.checkOrder(played.video)
    XCTAssertLessThan(Self.largestGap(played.video), 0.04)
  }

  // CT-02: the audio component changes from 5.1 to stereo on the same asset.
  func testAudioLayoutBoundary() async throws {
    let played = try await play(Self.fixture("bs4k-audio-layout-boundary.mmts"))
    XCTAssertNil(played.failure)
    let layouts = played.audio.map(\.channels).reduce(into: [UInt32]()) {
      if $0.last != $1 { $0.append($1) }
    }
    XCTAssertEqual(layouts, [6, 2], "one audio format change")
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    XCTAssertLessThan(Self.largestGap(played.video), 0.04)
    // The source itself has one gap at the encoder switch: an audio MPU
    // with three of its four access units, and the next MPU declared two
    // frames later (4 x 21.3 ms).
    let audioGaps = zip(played.audio, played.audio.dropFirst())
      .map { CMTimeGetSeconds(CMTimeSubtract($1.time, $0.time)) }.filter { $0 > 0.03 }
    XCTAssertEqual(audioGaps.count, 1)
    XCTAssertLessThanOrEqual(audioGaps.first ?? 0, 0.0854)
  }

  // CT-04: a terrestrial PMT version update with unchanged ES PIDs and types.
  func testTSPMTUpdateKeepsMedia() async throws {
    let played = try await play(Self.fixture("ts-pmt-update.ts"))
    XCTAssertNil(played.failure)
    XCTAssertEqual(Set(played.video.map(\.epoch)).count, 1)
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    let frame =
      played.video.count > 1
      ? zip(played.video, played.video.dropFirst()).map {
        CMTimeGetSeconds(CMTimeSubtract($1.time, $0.time))
      }.sorted()[played.video.count / 2]
      : 0
    // The fixture is cut mid-GOP at its end; its last pictures are not decodable.
    let end =
      played.video.last.map { CMTimeSubtract($0.time, CMTimeMake(value: 1, timescale: 2)) } ?? .zero
    let body = played.video.filter { CMTimeCompare($0.time, end) < 0 }
    XCTAssertLessThan(Self.largestGap(body), frame * 1.5)
    XCTAssertLessThan(Self.largestGap(played.audio), 0.03)
  }

  // CT-03: resolution and PID change; the old run drains and the new PID
  // starts at random access.
  func testTSResolutionChangeDrainsAndRestarts() async throws {
    let played = try await play(Self.fixture("ts-resolution-change.ts"))
    XCTAssertNil(played.failure)
    Self.checkOrder(played.video)
    Self.checkOrder(played.audio)
    let tracks = played.video.map(\.track).reduce(into: [PlaybackTrackID]()) {
      if $0.last != $1 { $0.append($1) }
    }
    XCTAssertEqual(tracks.count, 2, "the new video PID takes over once")
    // Measured independently from the recording: the old PID's last
    // picture presents at 5613.485389 s (its second field follows), and
    // the new PID's first random-access picture at 5614.019244 s.
    let old = played.video.filter { $0.track == tracks.first }
    let new = played.video.filter { $0.track == tracks.last }
    XCTAssertGreaterThanOrEqual(old.last.map { CMTimeGetSeconds($0.time) } ?? 0, 5613.485)
    XCTAssertEqual(new.first.map { CMTimeGetSeconds($0.time) } ?? 0, 5614.019244, accuracy: 0.001)
    // The source's 192 ms audio gap plus the preceding 21.3 ms frame.
    XCTAssertLessThanOrEqual(Self.largestGap(played.audio), 0.2134)
  }

  // CT-03 after a byte seek. The worker opens the head's PMT, whose PIDs end
  // at byte 7433896. From 102383117 the first media packets precede the next
  // PMT naming the new PIDs; from 11375901 the pre-roll crosses the change.
  func testByteSeekPastAPIDChangeStartsTheNewTracks() async throws {
    for offset: UInt64 in [102_383_117, 11_375_901] {
      let played = try await play(
        Self.fixture("ts-resolution-change.ts"), seek: .byteOffset(offset))
      XCTAssertNil(played.failure, "\(offset)")
      XCTAssertFalse(played.video.isEmpty, "\(offset)")
      XCTAssertFalse(played.audio.isEmpty, "\(offset)")
    }
  }

}
