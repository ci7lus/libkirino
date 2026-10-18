// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct PresentationScope: Sendable, Equatable {
  let sourceID: PlaybackSourceID
  let generation: UInt64
  let epoch: UInt64
}

struct PresentationIdentity: Sendable, Equatable {
  let scope: PresentationScope
  let nativeEpoch: UInt64
  let trackID: Int32
  let pts: PlaybackTime
  let duration: PlaybackTime
}

struct AppliedCaptionSnapshot: Sendable {
  let scope: CaptionScope
  let sequence: UInt64
  let image: CaptionImage?
  let position: PlaybackTime?
}

enum FrozenPresentationUnavailable: Sendable, Equatable {
  case noDisplayedVideo, unknownSurface, unsupportedPixelFormat, limit
  case rendererFailed, captionApplying, captionUnobserved
}

enum FrozenPresentationResult: Sendable {
  case available(FrozenPresentation)
  case unavailable(FrozenPresentationUnavailable)
}

final class FrozenPresentation: @unchecked Sendable {
  let sample: CMSampleBuffer
  let bytes: Int
  let identity: PresentationIdentity
  let caption: AppliedCaptionSnapshot
  init(
    sample: CMSampleBuffer, bytes: Int, identity: PresentationIdentity,
    caption: AppliedCaptionSnapshot
  ) {
    self.sample = sample
    self.bytes = bytes
    self.identity = identity
    self.caption = caption
  }
}

struct FrozenVideo: @unchecked Sendable {
  let sample: CMSampleBuffer
  let bytes: Int
  let identity: PresentationIdentity
  let captions: CaptionPresentationMailbox
  let captionScope: CaptionScope
  var presentation: FrozenPresentationResult {
    guard let caption = captions.frozenCaption(scope: captionScope) else {
      return .unavailable(captions.captionIsApplying ? .captionApplying : .captionUnobserved)
    }
    return .available(
      FrozenPresentation(sample: sample, bytes: bytes, identity: identity, caption: caption))
  }
}
