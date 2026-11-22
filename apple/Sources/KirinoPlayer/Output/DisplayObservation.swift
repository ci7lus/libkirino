// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo

public struct VideoObservationStamp: Sendable, Equatable, Codable {
  public let revision: UInt64
  public let uptimeNanoseconds: UInt64
}

struct ObservedVideo: @unchecked Sendable {
  let pixelBuffer: CVPixelBuffer
  let sample: CMSampleBuffer
  let identity: PresentationIdentity
  let output: CaptionOutputID
  let stamp: VideoObservationStamp
  let evidence: ImageCaptureFrameEvidence

  init(
    pixelBuffer: CVPixelBuffer, sample: CMSampleBuffer, identity: PresentationIdentity,
    output: CaptionOutputID, stamp: VideoObservationStamp,
    evidence: ImageCaptureFrameEvidence = .renderer
  ) {
    self.pixelBuffer = pixelBuffer
    self.sample = sample
    self.identity = identity
    self.output = output
    self.stamp = stamp
    self.evidence = evidence
  }
}

enum DisplayObservationUnavailable: Sendable, Equatable {
  case noDisplayedVideo, runningObservationUnavailable, ambiguousSample, stale, rendererFailed
}

enum DisplayObservationResult: Sendable {
  case available(ObservedVideo)
  case unavailable(DisplayObservationUnavailable)
}

enum DisplayObservation {
  static func capture(
    _ observation: OutputPresentation, candidates: [OwnedMedia],
    scope: PresentationScope, policy: ImageCaptureFramePolicy
  ) throws -> ObservedVideo {
    switch resolve(observation, candidates: candidates, scope: scope, output: .normal) {
    case .available(let video): return video
    case .unavailable(.rendererFailed): throw ImageCaptureFailure.unavailable(.outputUnavailable)
    case .unavailable(.stale): throw ImageCaptureFailure.stale
    case .unavailable(let reason):
      if policy == .currentPlaybackFrame {
        let matching = candidates.filter {
          covers(
            observation.clock, pts: CMSampleBufferGetPresentationTimeStamp($0.sample),
            duration: CMSampleBufferGetDuration($0.sample))
        }
        guard matching.count <= 1 else { throw ImageCaptureFailure.unavailable(.ambiguousSample) }
        if let media = matching.first, let pixel = CMSampleBufferGetImageBuffer(media.sample) {
          return video(
            media, pixel: pixel, scope: scope, output: .normal, stamp: observation.stamp,
            evidence: .playbackClock(PlaybackTime(observation.clock, epoch: scope.epoch)))
        }
      }
      switch reason {
      case .noDisplayedVideo: throw ImageCaptureFailure.unavailable(.noDisplayedVideo)
      case .runningObservationUnavailable:
        throw ImageCaptureFailure.unavailable(.runningObservationUnavailable)
      case .ambiguousSample: throw ImageCaptureFailure.unavailable(.ambiguousSample)
      default: throw ImageCaptureFailure.unavailable(.outputUnavailable)
      }
    }
  }

  static func resolve(
    _ observation: OutputPresentation, candidates: [OwnedMedia],
    scope: PresentationScope, output: CaptionOutputID
  ) -> DisplayObservationResult {
    guard !observation.failed else { return .unavailable(.rendererFailed) }
    guard let pixel = observation.pixelBuffer, let surface = observation.surfaceID else {
      return .unavailable(
        observation.rate == 0
          ? .noDisplayedVideo : .runningObservationUnavailable)
    }
    guard let media = OutputHistory.uniqueVideo(in: candidates, on: surface),
      media.sampleID != nil
    else { return .unavailable(.ambiguousSample) }
    guard media.workerGeneration == scope.generation,
      media.trackID.sourceID == scope.sourceID
    else { return .unavailable(.stale) }
    return .available(
      video(
        media, pixel: pixel, scope: scope, output: output,
        stamp: observation.stamp, evidence: .renderer))
  }

  static func video(
    _ media: OwnedMedia, pixel: CVPixelBuffer, scope: PresentationScope,
    output: CaptionOutputID, stamp: VideoObservationStamp,
    evidence: ImageCaptureFrameEvidence
  ) -> ObservedVideo {
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch,
      sampleID: media.sampleID, trackID: media.trackID,
      pts: PlaybackTime(
        CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    return ObservedVideo(
      pixelBuffer: pixel, sample: media.sample, identity: identity,
      output: output, stamp: stamp, evidence: evidence)
  }

  static func covers(_ clock: CMTime, pts: CMTime, duration: CMTime) -> Bool {
    let end = CMTimeAdd(pts, duration)
    return clock.isNumeric && pts.isNumeric && end.isNumeric
      && CMTimeCompare(pts, clock) <= 0 && CMTimeCompare(clock, end) < 0
  }
}
