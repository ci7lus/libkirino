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
}

enum DisplayObservationUnavailable: Sendable, Equatable {
  case noDisplayedVideo, runningObservationUnavailable, ambiguousSample, stale, rendererFailed
}

enum DisplayObservationResult: Sendable {
  case available(ObservedVideo)
  case unavailable(DisplayObservationUnavailable)
}

enum DisplayObservation {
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
      let sampleID = media.sampleID
    else { return .unavailable(.ambiguousSample) }
    guard media.workerGeneration == scope.generation,
      media.trackID.sourceID == scope.sourceID
    else { return .unavailable(.stale) }
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch,
      sampleID: sampleID, trackID: media.trackID,
      pts: PlaybackTime(
        CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    return .available(
      ObservedVideo(
        pixelBuffer: pixel, sample: media.sample,
        identity: identity, output: output, stamp: observation.stamp))
  }
}
