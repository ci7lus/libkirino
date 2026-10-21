// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import IOSurface
import XCTest

@testable import KirinoPlayer

final class DisplayObservationTests: XCTestCase, @unchecked Sendable {
  func testReusedSurfaceWithTwoCandidatesIsUnavailable() throws {
    let sample = try SyntheticSamples.video(at: CMTime(value: 1, timescale: 30))
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, "org.libkirino.presentation" as CFString,
      ["workerGeneration": NSNumber(value: 2)] as CFDictionary, .shouldPropagate)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30),
      presentationTimeStamp: CMTime(value: 2, timescale: 30), decodeTimeStamp: .invalid)
    var copy: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateCopyWithNewTiming(
        allocator: kCFAllocatorDefault, sampleBuffer: sample, sampleTimingEntryCount: 1,
        sampleTimingArray: &timing, sampleBufferOut: &copy), noErr)
    let source = PlaybackSourceID(value: 7)
    let track = PlaybackTrackID(sourceID: source, value: 1)
    var history = OutputHistory(maxFrames: 8, maxBytes: 1 << 20)
    for value in [sample, try XCTUnwrap(copy)] {
      history.append(
        OwnedMedia(
          sample: value, kind: .video, trackID: track, nativeEpoch: 0,
          formatID: 1, bytes: CVPixelBufferGetDataSize(pixel)))
    }
    let surface = try XCTUnwrap(CVPixelBufferGetIOSurface(pixel)?.takeUnretainedValue())
    XCTAssertNil(history.displayedVideo(on: IOSurfaceGetID(surface)))
  }
  private let source = PlaybackSourceID(value: 7)
  private func media(_ serial: UInt64, generation: UInt64 = 2) throws -> OwnedMedia {
    let sample = try SyntheticSamples.video(at: CMTime(value: 1, timescale: 30))
    return OwnedMedia(
      sample: sample, kind: .video,
      trackID: PlaybackTrackID(sourceID: source, value: 1), nativeEpoch: 0,
      formatID: 1, bytes: 64 * 48 * 4, workerGeneration: generation,
      sampleID: VideoSampleIdentity(
        serial: serial, decodedFrameSerial: serial, outputIndex: 0))
  }
  func testDisplayedAIsNotQueuedBAndRetainsPixels() throws {
    let displayed = try media(1)
    let queued = try media(2)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(displayed.sample))
    let observation = OutputPresentation(
      clock: .zero, pixelBuffer: pixel, rate: 1,
      failed: false, stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10))
    var history = OutputHistory(maxFrames: 8, maxBytes: 1 << 20)
    history.append(displayed)
    history.append(queued)
    let scope = PresentationScope(sourceID: source, generation: 2, epoch: 3)
    guard
      case .available(let result) = DisplayObservation.resolve(
        observation, candidates: history.samples, scope: scope, output: .normal)
    else { return XCTFail("Actual displayed surface must match A") }
    XCTAssertEqual(result.identity.sampleID, displayed.sampleID)
    XCTAssertNotEqual(result.identity.sampleID, queued.sampleID)
    XCTAssertEqual(result.stamp, observation.stamp)
    history.clear()
    XCTAssertEqual(CVPixelBufferGetWidth(result.pixelBuffer), 64)
    XCTAssertEqual(CMSampleBufferGetImageBuffer(result.sample), pixel)
  }
  func testOldGenerationCannotMatchRecycledSurface() throws {
    let old = try media(1, generation: 1)
    let observation = OutputPresentation(
      clock: .zero,
      pixelBuffer: CMSampleBufferGetImageBuffer(old.sample), rate: 0, failed: false,
      stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10))
    let scope = PresentationScope(sourceID: source, generation: 2, epoch: 3)
    guard
      case .unavailable(.stale) = DisplayObservation.resolve(
        observation, candidates: [old], scope: scope, output: .normal)
    else { return XCTFail("Old worker generation must be rejected") }
  }
  func testRunningNilObservationDoesNotSubstituteQueuedVideo() throws {
    let queued = try media(2)
    let observation = OutputPresentation(
      clock: .zero, pixelBuffer: nil, rate: 1,
      failed: false, stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10))
    let scope = PresentationScope(sourceID: source, generation: 2, epoch: 3)
    guard
      case .unavailable(.runningObservationUnavailable) = DisplayObservation.resolve(
        observation, candidates: [queued], scope: scope, output: .normal)
    else { return XCTFail("Enqueued video is not a displayed receipt") }
  }
  func testEqualPTSHasDistinctSampleIdentity() throws {
    let a = try media(1)
    let b = try media(2)
    XCTAssertEqual(
      CMSampleBufferGetPresentationTimeStamp(a.sample),
      CMSampleBufferGetPresentationTimeStamp(b.sample))
    XCTAssertNotEqual(a.sampleID, b.sampleID)
  }

  func testObservationOwnsPixelsAfterHistoryAndMediaOwnerAreReleased() throws {
    weak var released: OwnedMedia?
    let observed: ObservedVideo = try {
      let value = try media(3)
      released = value
      let observation = OutputPresentation(
        clock: .zero,
        pixelBuffer: CMSampleBufferGetImageBuffer(value.sample), rate: 0, failed: false,
        stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 10))
      var history = OutputHistory(maxFrames: 8, maxBytes: 1 << 20)
      history.append(value)
      guard
        case .available(let result) = DisplayObservation.resolve(
          observation,
          candidates: history.samples,
          scope: PresentationScope(sourceID: source, generation: 2, epoch: 3),
          output: .normal)
      else { throw NSError(domain: "DisplayObservationTests", code: 1) }
      history.clear()
      return result
    }()
    XCTAssertNil(released)
    XCTAssertEqual(CVPixelBufferGetWidth(observed.pixelBuffer), 64)
    XCTAssertNotNil(CMSampleBufferGetImageBuffer(observed.sample))
  }

}
