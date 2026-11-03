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

  private func arib(_ count: Int) async throws -> [CMSampleBuffer] {
    let worker = MediaWorker()
    let collector = Collector()
    let selections = worker.events.consumeSelectionResults { result in
      let first = collector.lock.withLock {
        defer { collector.source = collector.source ?? result.sourceID }
        return collector.source == nil
      }
      // Video is not needed to reach the 22.2 section; turn it off before
      // 8K frames accumulate.
      if first {
        worker.selectVideo(
          VideoSelectionCommand(
            AudioSelectionCommand(
              sourceID: result.sourceID, requestRevision: 1, target: .disabled, dualMono: .default,
              position: .init(value: 0, timescale: 1, valid: false))))
      }
    }
    let enough = expectation(description: "worker delivers 22.2 audio")
    let consumer = Task {
      for await event in worker.events {
        if case .failed(let failure, _, _) = event { XCTFail("8K worker failed \(failure)") }
        if case .media(let media, _) = event, media.kind == .audio,
          let format = CMSampleBufferGetFormatDescription(media.sample),
          CMAudioFormatDescriptionGetStreamBasicDescription(format)?.pointee.mChannelsPerFrame == 24
        {
          let done = collector.lock.withLock {
            collector.samples.append(media.sample)
            return collector.samples.count == count
          }
          if done { enough.fulfill() }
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
    // Decoded 22.2 order with its CoreAudio CICP_13 labels.
    XCTAssertEqual(
      labels,
      [
        kAudioChannelLabel_Left, kAudioChannelLabel_Right, kAudioChannelLabel_Center,
        kAudioChannelLabel_LFE2, kAudioChannelLabel_RearSurroundLeft,
        kAudioChannelLabel_RearSurroundRight,
        kAudioChannelLabel_LeftWide, kAudioChannelLabel_RightWide,
        kAudioChannelLabel_CenterSurround,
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
    try await Task.sleep(nanoseconds: 500_000_000)
    XCTAssertNotEqual(renderer.status, .failed, "\(String(describing: renderer.error))")
    XCTAssertNil(renderer.error)
    XCTAssertGreaterThan(CMTimeGetSeconds(CMTimeSubtract(synchronizer.currentTime(), start)), 0.2)
    synchronizer.setRate(0, time: synchronizer.currentTime())
    renderer.flush()
  }
}
