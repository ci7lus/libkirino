// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

struct FrozenCoverFrame: @unchecked Sendable {
  let sample: CMSampleBuffer
}

private final class FrozenCaptionReceipt: @unchecked Sendable {
  private let lock = NSLock()
  private var applied: AppliedCaptionSnapshot?
  private let mailbox: CaptionPresentationMailbox
  private let identity: PresentationIdentity
  private let scope: CaptionScope
  init(_ mailbox: CaptionPresentationMailbox, scope: CaptionScope, identity: PresentationIdentity) {
    self.identity = identity
    self.mailbox = mailbox
    self.scope = scope
  }
  var snapshot: AppliedCaptionSnapshot? {
    lock.withLock {
      if let current = mailbox.appliedCaption, current.identity == identity {
        applied = current
      } else if applied == nil, let initial = mailbox.frozenCaption(scope: scope) {
        applied = initial.identifying(identity)
      }
      return applied
    }
  }
}

public struct PresentationScope: Sendable, Equatable {
  public let sourceID: PlaybackSourceID
  public let generation: UInt64
  public let epoch: UInt64
}

public struct VideoSampleIdentity: Sendable, Equatable, Hashable, Codable {
  public let serial: UInt64
  /// For a restored film picture, the first decoded frame that supplied a field.
  public let decodedFrameSerial: UInt64
  /// Zero for a progressive or restored film picture. Otherwise the 1-based output within
  /// its decoded frame: 1 and 2 per field, 1 per frame.
  public let outputIndex: UInt8
}

public struct PresentationIdentity: Sendable, Equatable {
  public let scope: PresentationScope
  public let nativeEpoch: UInt64
  public let sampleID: VideoSampleIdentity?
  public let trackID: PlaybackTrackID
  public let pts: PlaybackTime
  public let duration: PlaybackTime
}

public struct AppliedCaptionSnapshot: Sendable {
  public let activity: PlaybackOutputActivity
  public let routeRevision: UInt64
  let geometry: ResolvedCaptionGeometry?
  public let scope: CaptionScope
  public let sequence: UInt64
  public let output: CaptionOutputID
  public let identity: PresentationIdentity?
  public let caption: AppliedCaptionPlane
  public let superimpose: AppliedCaptionPlane
  public let image: CaptionImage?
  public let position: PlaybackTime?
  init(
    scope: CaptionScope, sequence: UInt64, image: CaptionImage?, position: PlaybackTime?,
    output: CaptionOutputID = .normal, identity: PresentationIdentity? = nil,
    caption: AppliedCaptionPlane = .unobserved, superimpose: AppliedCaptionPlane = .unobserved,
    geometry: ResolvedCaptionGeometry? = nil,
    activity: PlaybackOutputActivity = .active, routeRevision: UInt64 = 0
  ) {
    self.activity = activity
    self.routeRevision = routeRevision
    self.geometry = geometry
    self.scope = scope
    self.sequence = sequence
    self.image = image
    self.position = position
    self.output = output
    self.identity = identity
    self.caption = caption
    self.superimpose = superimpose
  }
  static func composite(_ results: [CaptionRenderResult]) -> CaptionImage? {
    CaptionImage(
      combining: [CaptionPlane.caption, .superimpose].compactMap { plane in
        results.first { $0.key.plane == plane }?.image
      },
      canvas: results.max { $0.key.scope.revision < $1.key.scope.revision }?.image?.size)
  }
  init(
    scope: CaptionScope, sequence: UInt64, results: [CaptionRenderResult],
    position: PlaybackTime,
    output: CaptionOutputID = .normal, identity: PresentationIdentity? = nil,
    geometry: ResolvedCaptionGeometry? = nil
  ) {
    self.init(
      scope: scope, sequence: sequence,
      image: Self.composite(results),
      position: position,
      output: output, identity: identity,
      caption: AppliedCaptionPlane(result: results.first { $0.key.plane == .caption }),
      superimpose: AppliedCaptionPlane(
        result: results.first { $0.key.plane == .superimpose }),
      geometry: geometry
    )
  }
  func activity(_ value: OutputActivitySnapshot) -> Self {
    Self(
      scope: scope, sequence: sequence, image: value.activity == .active ? image : nil,
      position: position, output: output, identity: identity,
      caption: value.activity == .active ? caption : caption.releasingImage(),
      superimpose: value.activity == .active ? superimpose : superimpose.releasingImage(),
      geometry: geometry,
      activity: value.activity, routeRevision: value.routeRevision)
  }
  func identifying(_ identity: PresentationIdentity) -> Self {
    Self(
      scope: scope, sequence: sequence, image: image, position: position, output: output,
      identity: identity, caption: caption, superimpose: superimpose, geometry: geometry,
      activity: activity, routeRevision: routeRevision)
  }
  func scoped(_ scope: CaptionScope, sequence: UInt64) -> Self {
    Self(
      scope: scope, sequence: sequence, image: image, position: position, output: output,
      identity: identity, caption: caption, superimpose: superimpose, geometry: geometry)
  }
  func hiding(sequence: UInt64) -> Self {
    Self(
      scope: scope, sequence: sequence, image: nil, position: position, output: output,
      identity: identity, caption: caption.hiding(), superimpose: superimpose.hiding(),
      geometry: geometry)
  }
}

public enum FrozenPresentationUnavailable: Sendable, Equatable {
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
  let proof: NativeClockProof?
  private let receipt: FrozenCaptionReceipt
  init(
    sample: CMSampleBuffer, bytes: Int, identity: PresentationIdentity,
    captions: CaptionPresentationMailbox, captionScope: CaptionScope,
    proof: NativeClockProof? = nil
  ) {
    self.proof = proof
    self.sample = sample
    self.bytes = bytes
    self.identity = identity
    self.captions = captions
    self.captionScope = captionScope
    receipt = FrozenCaptionReceipt(captions, scope: captionScope, identity: identity)
  }
  var presentation: FrozenPresentationResult {
    guard let caption = receipt.snapshot else {
      return .unavailable(captions.captionIsApplying ? .captionApplying : .captionUnobserved)
    }
    return .available(
      FrozenPresentation(sample: sample, bytes: bytes, identity: identity, caption: caption))
  }
}
