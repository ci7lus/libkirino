// SPDX-License-Identifier: MPL-2.0
import CoreMedia

/// Shared timeline evidence. This never owns a sample buffer or decoded pixel surface.
struct MediaEvidenceHistory: Sendable {
  struct Record: Sendable {
    let kind: PlaybackTrack.Kind
    let stamp: MediaSourceStamp?
    let video: CaptionVideoRecord?
    let identity: PresentationIdentity?
    let proof: NativeClockProof?
    let pts: CMTime
    init(_ media: OwnedMedia, epoch: UInt64) {
      kind = media.kind
      stamp = media.sourceStamp
      video = CaptionVideoRecord(media)
      proof = media.clockProof
      let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
      self.pts = pts
      identity = media.workerGeneration.map { generation in
        .init(
          scope: .init(sourceID: media.trackID.sourceID, generation: generation, epoch: epoch),
          nativeEpoch: media.nativeEpoch, sampleID: media.sampleID, trackID: media.trackID,
          pts: .init(pts, epoch: epoch),
          duration: .init(CMSampleBufferGetDuration(media.sample), epoch: epoch))
      }
    }
  }
  private(set) var records: [Record] = []
  let maxRecordsPerKind: Int
  mutating func append(_ media: OwnedMedia, epoch: UInt64) {
    records.append(Record(media, epoch: epoch))
    while records.filter({ $0.kind == media.kind }).count > maxRecordsPerKind {
      records.remove(at: records.firstIndex { $0.kind == media.kind }!)
    }
  }
  mutating func trim(at clock: CMTime) {
    guard clock.isNumeric else { return }
    for kind in [PlaybackTrack.Kind.audio, .video] {
      let latest = records.filter { $0.kind == kind && CMTimeCompare($0.pts, clock) <= 0 }
        .map(\.pts).max { CMTimeCompare($0, $1) < 0 }
      if let latest {
        records.removeAll { $0.kind == kind && CMTimeCompare($0.pts, latest) < 0 }
      }
    }
  }
  func sourceStamp(at clock: CMTime, kind: PlaybackTrack.Kind) -> MediaSourceStamp? {
    var latest: MediaSourceStamp?
    for record in records {
      guard record.kind == kind, let stamp = record.stamp,
        stamp.pts.valid, CMTimeCompare(stamp.pts.cmTime, clock) <= 0
      else { continue }
      if let previous = latest, CMTimeCompare(stamp.pts.cmTime, previous.pts.cmTime) <= 0 {
        continue
      }
      latest = stamp
    }
    return latest
  }
  func captionVideo(
    at position: CMTime, source: PlaybackSourceID, generation: UInt64,
    nativeEpoch: UInt64, videoRevision: UInt64
  ) -> CaptionVideoRecord? {
    records.compactMap(\.video).filter {
      $0.source == source && $0.generation == generation && $0.nativeEpoch == nativeEpoch
        && $0.videoRevision == videoRevision && CMTimeCompare($0.pts, position) <= 0
    }.max { CMTimeCompare($0.pts, $1.pts) < 0 }
  }
  func proof(for identity: PresentationIdentity) -> NativeClockProof? {
    records.first { $0.identity == identity }?.proof
  }
  mutating func removeVideo() { records.removeAll { $0.kind == .video } }
  mutating func removeAudio() { records.removeAll { $0.kind == .audio } }
  mutating func clear() { records.removeAll() }
}
