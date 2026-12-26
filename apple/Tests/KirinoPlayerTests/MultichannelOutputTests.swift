// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

/// 22.2-channel audio from a local BS8K recording, delivered directly as
/// labelled 24-channel PCM. The recording is a local fixture that is not
/// distributed.
final class MultichannelOutputTests: XCTestCase, @unchecked Sendable {
  private var fixture: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/bs8k-multichannel.mmts")
  }

  private final class Collector: @unchecked Sendable {
    let lock = NSLock()
    var samples: [CMSampleBuffer] = []
    var source: PlaybackSourceID?
  }

  /// Runs the worker on the recording in one output mode and collects audio
  /// samples that `keep` accepts until `done` holds.
  private func collect(
    output: AudioOutputMode, keep: @escaping @Sendable (CMSampleBuffer) -> Bool,
    done: @escaping @Sendable ([CMSampleBuffer]) -> Bool
  ) async throws -> [CMSampleBuffer] {
    // Preparing the 8K recording can exceed the default 60 s deadline on a
    // loaded host; the deadline is not what these cases measure.
    let worker = MediaWorker(limits: PlaybackLimits(maxPrepareMilliseconds: 240_000))
    let collector = Collector()
    let selections = worker.events.consumeSelectionResults { result in
      let first = collector.lock.withLock {
        defer { collector.source = collector.source ?? result.sourceID }
        return collector.source == nil
      }
      // Video is not needed to reach the 22.2 section; turn it off before
      // 8K frames accumulate.
      if first {
        let invalid = PlaybackTime(value: 0, timescale: 1, valid: false)
        worker.selectVideo(
          VideoSelectionCommand(
            AudioSelectionCommand(
              sourceID: result.sourceID, requestRevision: 1, target: .disabled, dualMono: .default,
              position: invalid)))
        if output != .direct {
          worker.selectAudio(
            AudioSelectionCommand(
              sourceID: result.sourceID, requestRevision: 1, target: .automatic,
              dualMono: .default, position: invalid, output: output))
        }
      }
    }
    let enough = expectation(description: "worker delivers the requested audio")
    let consumer = Task {
      for await event in worker.events {
        if case .failed(let failure, _, let diagnostic, _) = event {
          XCTFail("8K worker failed \(failure) \(diagnostic)")
        }
        if case .media(let media, _) = event, media.kind == .audio, keep(media.sample) {
          let finished = collector.lock.withLock {
            let was = done(collector.samples)
            if !was { collector.samples.append(media.sample) }
            return !was && done(collector.samples)
          }
          if finished { enough.fulfill() }
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1)
    await fulfillment(of: [enough], timeout: 300)
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    return collector.lock.withLock { collector.samples }
  }

  private static func channels(_ sample: CMSampleBuffer) -> UInt32? {
    guard let format = CMSampleBufferGetFormatDescription(sample) else { return nil }
    return CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame
  }

  private static func labels(_ sample: CMSampleBuffer) throws -> [AudioChannelLabel] {
    let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(sample))
    var size = 0
    let layout = try XCTUnwrap(CMAudioFormatDescriptionGetChannelLayout(format, sizeOut: &size))
    XCTAssertEqual(layout.pointee.mChannelLayoutTag, kAudioChannelLayoutTag_UseChannelDescriptions)
    let count = Int(layout.pointee.mNumberChannelDescriptions)
    let offset = try XCTUnwrap(MemoryLayout<AudioChannelLayout>.offset(of: \.mChannelDescriptions))
    let descriptions = (UnsafeRawPointer(layout) + offset).assumingMemoryBound(
      to: AudioChannelDescription.self)
    return (0..<count).map { descriptions[$0].mChannelLabel }
  }

  private func arib(_ count: Int) async throws -> [CMSampleBuffer] {
    try await collect(
      output: .direct, keep: { Self.channels($0) == 24 }, done: { $0.count == count })
  }

  /// The 22.2 section in 5.1 and stereo modes: the worker delivers the B32
  /// downmix as labelled 6- and 2-channel PCM at the same presentation times.
  func testDownmixModesDeliverLabelledPCMFromTheTwentyTwoPointTwoSection() async throws {
    let direct = try await arib(24)
    XCTAssertEqual(direct.count, 24, "worker delivered no 22.2 audio")
    let times = Set(direct.map { CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp($0)) })
    let expectations: [(AudioOutputMode, UInt32, [AudioChannelLabel])] = [
      (
        .surround51, 6,
        [
          kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_Center,
          kAudioChannelLabel_LFEScreen, kAudioChannelLabel_LeftSurround,
          kAudioChannelLabel_RightSurround,
        ]
      ),
      (.stereo, 2, [kAudioChannelLabel_Left, kAudioChannelLabel_Right]),
    ]
    for (mode, channels, labels) in expectations {
      let converted = try await collect(
        output: mode,
        keep: { times.contains(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp($0))) },
        done: { $0.count == times.count })
      XCTAssertEqual(converted.count, times.count, "\(mode)")
      for (sample, source) in zip(converted, direct) {
        XCTAssertEqual(Self.channels(sample), channels, "\(mode)")
        XCTAssertEqual(try Self.labels(sample), labels, "\(mode)")
        XCTAssertEqual(CMSampleBufferGetNumSamples(sample), CMSampleBufferGetNumSamples(source))
      }
      // Program audio is present after the downmix.
      var peak: Float = 0
      for sample in converted {
        guard let block = CMSampleBufferGetDataBuffer(sample) else { continue }
        var pcm = [Float](repeating: 0, count: CMBlockBufferGetDataLength(block) / 4)
        pcm.withUnsafeMutableBytes {
          _ = CMBlockBufferCopyDataBytes(
            block, atOffset: 0, dataLength: $0.count, destination: $0.baseAddress!)
        }
        XCTAssertTrue(pcm.allSatisfy { $0.isFinite && abs($0) <= 1 }, "\(mode)")
        peak = max(peak, pcm.map(abs).max() ?? 0)
      }
      XCTAssertGreaterThan(peak, 0, "\(mode)")
    }
  }

  func testDirectLabelledTwentyTwoPointTwoReachesTheRendererClock() async throws {
    let samples = try await arib(40)
    let first = try XCTUnwrap(samples.first, "worker delivered no 22.2 audio")
    let format = try XCTUnwrap(CMSampleBufferGetFormatDescription(first))
    XCTAssertEqual(
      CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame, 24)
    var size = 0
    let layout = try XCTUnwrap(CMAudioFormatDescriptionGetChannelLayout(format, sizeOut: &size))
    let count = Int(layout.pointee.mNumberChannelDescriptions)
    XCTAssertEqual(count, 24)
    let offset = try XCTUnwrap(MemoryLayout<AudioChannelLayout>.offset(of: \.mChannelDescriptions))
    let descriptions = (UnsafeRawPointer(layout) + offset).assumingMemoryBound(
      to: AudioChannelDescription.self)
    let labels = (0..<count).map { descriptions[$0].mChannelLabel }
    // Decoded 22.2 order with its CoreAudio CICP_13 labels: FL/FR are the
    // +-60 degree pair (LeftWide), FLc/FRc the +-30 degree pair (Left).
    XCTAssertEqual(
      labels,
      [
        kAudioChannelLabel_LeftWide, kAudioChannelLabel_RightWide, kAudioChannelLabel_Center,
        kAudioChannelLabel_LFE2, kAudioChannelLabel_RearSurroundLeft,
        kAudioChannelLabel_RearSurroundRight,
        kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_CenterSurround,
        kAudioChannelLabel_LeftSideSurround, kAudioChannelLabel_RightSideSurround,
        kAudioChannelLabel_TopCenterSurround, kAudioChannelLabel_VerticalHeightLeft,
        kAudioChannelLabel_VerticalHeightCenter, kAudioChannelLabel_VerticalHeightRight,
        kAudioChannelLabel_LeftTopRear, kAudioChannelLabel_CenterTopRear,
        kAudioChannelLabel_RightTopRear,
        kAudioChannelLabel_LFE3, kAudioChannelLabel_LeftTopMiddle,
        kAudioChannelLabel_RightTopMiddle,
        kAudioChannelLabel_CenterBottom, kAudioChannelLabel_LeftBottom,
        kAudioChannelLabel_RightBottom,
      ])

    // Volume 0: the renderer runs its clock without changing the audio route.
    let renderer = AVSampleBufferAudioRenderer()
    renderer.volume = 0
    let synchronizer = AVSampleBufferRenderSynchronizer()
    synchronizer.addRenderer(renderer)
    let start = CMSampleBufferGetPresentationTimeStamp(samples[0])
    for sample in samples { renderer.enqueue(sample) }
    synchronizer.setRate(1, time: start)
    // The renderer can take a while to start its clock.
    func elapsed() -> Double {
      CMTimeGetSeconds(CMTimeSubtract(synchronizer.currentTime(), start))
    }
    let deadline = ContinuousClock.now + .seconds(5)
    while elapsed() <= 0.2, renderer.status != .failed, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    XCTAssertNotEqual(renderer.status, .failed, "\(String(describing: renderer.error))")
    XCTAssertNil(renderer.error)
    XCTAssertGreaterThan(elapsed(), 0.2)
    synchronizer.setRate(0, time: synchronizer.currentTime())
    renderer.flush()
  }

  func testB62CaptionsReachTheWorkerStore() async throws {
    let worker = MediaWorker(limits: PlaybackLimits(maxPrepareMilliseconds: 240_000))
    let collector = Collector()
    let selections = worker.events.consumeSelectionResults { result in
      let first = collector.lock.withLock {
        defer { collector.source = collector.source ?? result.sourceID }
        return collector.source == nil
      }
      if first {
        worker.selectVideo(
          VideoSelectionCommand(
            AudioSelectionCommand(
              sourceID: result.sourceID, requestRevision: 1, target: .disabled, dualMono: .default,
              position: .init(value: 0, timescale: 1, valid: false))))
      }
    }
    let fedBoth = expectation(description: "both B62 documents reach a worker store")
    // Stores are replaced at each native epoch; count every published one.
    let timelines = Locked<[CaptionTimeline]>([])
    let consumer = Task {
      for await event in worker.events {
        switch event {
        case .captions(let captions, _):
          if let captions { timelines.withLock { $0.append(captions) } }
        case .failed(let failure, _, _, _): XCTFail("8K worker failed \(failure)")
        default: break
        }
        worker.events.acknowledgeUnstaged(event)
      }
    }
    worker.start(
      source: try PreparedSource(PlaybackSourceContext(.file(fixture))), purpose: .prepare,
      service: .automatic,
      generation: 1)
    let poll = Task {
      while !Task.isCancelled {
        if timelines.withLock({ $0 }).reduce(0, { $0 + $1.stats.fed }) >= 2 {
          fedBoth.fulfill()
          return
        }
        try? await Task.sleep(nanoseconds: 200_000_000)
      }
    }
    await fulfillment(of: [fedBoth], timeout: 600)
    poll.cancel()
    let published = timelines.withLock { $0 }
    XCTAssertFalse(published.isEmpty, "no caption store was created")
    let fed = published.reduce(0) { $0 + $1.stats.fed }
    let rejected = published.reduce(0) { $0 + $1.stats.rejected }
    worker.cancel()
    selections.cancel()
    await worker.join()
    consumer.cancel()
    XCTAssertEqual(fed, 2)
    XCTAssertEqual(rejected, 0)
  }
}

private final class Locked<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var value: Value
  init(_ value: Value) { self.value = value }
  func withLock<R>(_ body: (inout Value) -> R) -> R {
    lock.lock()
    defer { lock.unlock() }
    return body(&value)
  }
}
