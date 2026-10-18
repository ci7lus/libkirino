// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

struct FrozenCoverFrame: @unchecked Sendable {
  let sample: CMSampleBuffer
}

private final class FrozenCaptionReceipt: @unchecked Sendable {
  private let lock = NSLock()
  private var applied: AppliedCaptionSnapshot?
  private var mailbox: CaptionPresentationMailbox?
  private let scope: CaptionScope
  init(_ mailbox: CaptionPresentationMailbox, scope: CaptionScope) {
    self.mailbox = mailbox
    self.scope = scope
  }
  var snapshot: AppliedCaptionSnapshot? {
    lock.withLock {
      if let applied { return applied }
      guard let value = mailbox?.frozenCaption(scope: scope) else { return nil }
      applied = value
      mailbox = nil
      return value
    }
  }
}

struct PresentationScope: Sendable, Equatable {
  let sourceID: PlaybackSourceID
  let generation: UInt64
  let epoch: UInt64
}

struct PresentationIdentity: Sendable, Equatable {
  let scope: PresentationScope
  let nativeEpoch: UInt64
  let trackID: PlaybackTrackID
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
  private let receipt: FrozenCaptionReceipt
  init(
    sample: CMSampleBuffer, bytes: Int, identity: PresentationIdentity,
    captions: CaptionPresentationMailbox, captionScope: CaptionScope
  ) {
    self.sample = sample
    self.bytes = bytes
    self.identity = identity
    self.captions = captions
    self.captionScope = captionScope
    receipt = FrozenCaptionReceipt(captions, scope: captionScope)
  }
  var presentation: FrozenPresentationResult {
    guard let caption = receipt.snapshot else {
      return .unavailable(captions.captionIsApplying ? .captionApplying : .captionUnobserved)
    }
    return .available(
      FrozenPresentation(sample: sample, bytes: bytes, identity: identity, caption: caption))
  }
}
