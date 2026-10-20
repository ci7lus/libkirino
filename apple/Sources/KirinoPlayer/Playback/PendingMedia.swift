// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct PendingMedia {
  private var samples: [OwnedMedia] = []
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
  var videoCandidates: [OwnedMedia] { samples.filter { $0.kind == .video } }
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
  mutating func append(_ media: OwnedMedia) {
    precondition(canAppend(media))
    samples.append(media)
    bytes += media.bytes
  }
  func contains(_ media: OwnedMedia) -> Bool { samples.contains { $0 === media } }
  @discardableResult mutating func remove(_ media: OwnedMedia) -> Bool {
    guard let index = samples.firstIndex(where: { $0 === media }) else { return false }
    let removed = samples.remove(at: index)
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
      $0.releaseStaging()
      return true
    }
  }
  mutating func clear() {
    for sample in samples { sample.releaseStaging() }
    samples.removeAll()
    bytes = 0
  }
}
