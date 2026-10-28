// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct PendingMedia {
  private var samples: [OwnedMedia] = []
  private var deferredPiP: Set<ObjectIdentifier> = []
  private(set) var bytes = 0
  let maxFrames: Int
  let maxBytes: Int
  let audioFrames = 127

  init(limits: PlaybackLimits) {
    maxFrames = limits.maxPendingMedia - 1
    maxBytes = limits.pendingBytesPerKind
  }

  var isEmpty: Bool { samples.isEmpty }
  var count: Int { samples.count }
  #if DEBUG
    func diagnosticSnapshot() -> MediaQueueDiagnosticSnapshot {
      var value = MediaQueueDiagnosticSnapshot()
      for sample in samples {
        if sample.kind == .video {
          value.videoCount += 1
          value.videoBytes += sample.bytes
        } else {
          value.audioCount += 1
          value.audioBytes += sample.bytes
        }
      }
      return value
    }
  #endif
  var videoCandidates: [OwnedMedia] { samples.filter { $0.kind == .video } }
  var hasDeferredPiP: Bool { !deferredPiP.isEmpty }
  func needsPiP(_ media: OwnedMedia) -> Bool { deferredPiP.contains(ObjectIdentifier(media)) }
  mutating func didOfferPiP(_ media: OwnedMedia) { deferredPiP.remove(ObjectIdentifier(media)) }
  mutating func deferVideoForPiP(scope: PresentationScope) {
    for media in samples where OutputSamples.canPresentInPictureInPicture(media, scope: scope) {
      deferredPiP.insert(ObjectIdentifier(media))
    }
  }
  mutating func cancelDeferredPiP() {
    for media in samples where needsPiP(media) { media.releasePiPStaging() }
    deferredPiP.removeAll()
  }
  func first(_ kind: PlaybackTrack.Kind) -> OwnedMedia? { samples.first { $0.kind == kind } }
  var firstPTS: CMTime? {
    samples.map { CMSampleBufferGetPresentationTimeStamp($0.sample) }.filter(\.isNumeric).min {
      CMTimeCompare($0, $1) < 0
    }
  }
  func canAppend(_ media: OwnedMedia) -> Bool {
    let lane = samples.filter { $0.kind == media.kind }
    return lane.count < (media.kind == .audio ? audioFrames : maxFrames)
      && media.bytes <= maxBytes - lane.reduce(0) { $0 + $1.bytes }
  }
  mutating func append(_ media: OwnedMedia, deferredPiP: Bool = false) {
    precondition(canAppend(media))
    samples.append(media)
    if deferredPiP { self.deferredPiP.insert(ObjectIdentifier(media)) }
    bytes += media.bytes
  }
  func contains(_ media: OwnedMedia) -> Bool { samples.contains { $0 === media } }
  @discardableResult mutating func remove(_ media: OwnedMedia) -> Bool {
    guard let index = samples.firstIndex(where: { $0 === media }) else { return false }
    let removed = samples.remove(at: index)
    deferredPiP.remove(ObjectIdentifier(removed))
    bytes -= removed.bytes
    removed.releaseStaging()
    return true
  }
  mutating func removeVideo() { remove(kind: .video) }
  mutating func removeAudio() { remove(kind: .audio) }
  private mutating func remove(kind: PlaybackTrack.Kind) {
    samples.removeAll {
      guard $0.kind == kind else { return false }
      bytes -= $0.bytes
      deferredPiP.remove(ObjectIdentifier($0))
      $0.releaseStaging()
      return true
    }
  }
  mutating func clear() {
    deferredPiP.removeAll()
    for sample in samples { sample.releaseStaging() }
    samples.removeAll()
    bytes = 0
  }
}
