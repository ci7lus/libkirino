// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

struct OutputHistory: Sendable {
  private(set) var samples: [OwnedMedia] = []
  private struct CaptureAdmission: Sendable {
    let scope: PresentationScope
    let route: UInt64
    var ids: Set<VideoSampleIdentity> = []
  }
  private var captureAdmission: CaptureAdmission?

  mutating func recordVideoAcceptance(_ media: OwnedMedia, scope: PresentationScope, route: UInt64)
  {
    guard let id = media.sampleID else { return }
    if captureAdmission?.scope != scope || captureAdmission?.route != route {
      captureAdmission = CaptureAdmission(scope: scope, route: route)
    }
    if let count = captureAdmission?.ids.count, count >= maxFrames {
      captureAdmission?.ids.formIntersection(samples.compactMap(\.sampleID))
    }
    captureAdmission?.ids.insert(id)
  }

  func captureVideo(
    scope: PresentationScope, route: UInt64, nativeEpoch: UInt64,
    track: PlaybackTrackID, videoRevision: UInt64
  ) -> [OwnedMedia] {
    guard let admission = captureAdmission, admission.scope == scope,
      admission.route == route
    else { return [] }
    return samples.filter { media in
      Self.matchesVideo(
        media, scope: scope, nativeEpoch: nativeEpoch,
        track: track, videoRevision: videoRevision)
        && media.sampleID.map { admission.ids.contains($0) } == true
    }
  }

  private static func matchesVideo(
    _ media: OwnedMedia, scope: PresentationScope,
    nativeEpoch: UInt64, track: PlaybackTrackID,
    videoRevision: UInt64
  ) -> Bool {
    media.kind == .video && media.workerGeneration == scope.generation
      && media.trackID.sourceID == scope.sourceID && media.trackID == track
      && media.nativeEpoch == nativeEpoch && media.videoRevision == videoRevision
  }
  private struct PiPHandover: Sendable {
    let id: UUID
    let scope: PresentationScope
    let nativeEpoch, selection: UInt64
    let track: PlaybackTrackID
    let through, end: CMTime
    var admitted = CMTime.invalid
    func contains(_ media: OwnedMedia) -> Bool {
      OutputSamples.canPresentInPictureInPicture(media, scope: scope)
        && media.trackID == track && media.nativeEpoch == nativeEpoch
        && media.videoRevision == selection
        && CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(media.sample), through) <= 0
    }
  }
  private var pipHandover: PiPHandover?
  var pipHandoverID: UUID? { pipHandover?.id }
  func hasUnadmittedPiPHandover(at clock: CMTime) -> Bool {
    guard let handover = pipHandover else { return false }
    return samples.contains {
      let pts = CMSampleBufferGetPresentationTimeStamp($0.sample)
      let end = CMTimeAdd(pts, CMSampleBufferGetDuration($0.sample))
      return handover.contains($0)
        && (!handover.admitted.isNumeric || CMTimeCompare(pts, handover.admitted) > 0)
        && (!clock.isNumeric || CMTimeCompare(end, clock) > 0)
    }
  }
  mutating func resetPiPHandoverProgress() { pipHandover?.admitted = .invalid }
  mutating func beginPiPHandover(
    scope: PresentationScope, nativeEpoch: UInt64,
    track: PlaybackTrackID, selection: UInt64
  ) {
    guard
      let last = samples.filter({
        OutputSamples.canPresentInPictureInPicture($0, scope: scope)
          && $0.trackID == track && $0.nativeEpoch == nativeEpoch
          && $0.videoRevision == selection
      }).max(by: {
        CMTimeCompare(
          CMSampleBufferGetPresentationTimeStamp($0.sample),
          CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
      })
    else {
      pipHandover = nil
      return
    }
    let through = CMSampleBufferGetPresentationTimeStamp(last.sample)
    let end = CMTimeAdd(through, CMSampleBufferGetDuration(last.sample))
    guard through.isNumeric, end.isNumeric else {
      pipHandover = nil
      return
    }
    pipHandover = .init(
      id: UUID(), scope: scope, nativeEpoch: nativeEpoch,
      selection: selection, track: track, through: through, end: end)
  }
  func nextPiPHandover(at clock: CMTime, leadFrames: Int) -> OwnedMedia? {
    guard let handover = pipHandover else { return nil }
    return samples.filter {
      let pts = CMSampleBufferGetPresentationTimeStamp($0.sample)
      let duration = CMSampleBufferGetDuration($0.sample)
      let end = CMTimeAdd(pts, duration)
      return handover.contains($0) && pts.isNumeric && end.isNumeric
        && (!handover.admitted.isNumeric || CMTimeCompare(pts, handover.admitted) > 0)
        && (!clock.isNumeric || CMTimeCompare(end, clock) > 0)
        && videoIsWithinActiveLead(
          pts: pts, duration: duration, clock: clock,
          frames: leadFrames)
    }.min {
      CMTimeCompare(
        CMSampleBufferGetPresentationTimeStamp($0.sample),
        CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
    }
  }
  mutating func admitPiPHandover(_ media: OwnedMedia, id: UUID) {
    guard var handover = pipHandover, handover.id == id, handover.contains(media) else { return }
    handover.admitted = CMSampleBufferGetPresentationTimeStamp(media.sample)
    pipHandover = handover
  }
  mutating func cancelPiPHandover() { pipHandover = nil }
  mutating func suspendNormalVideo() {
    guard let handover = pipHandover else {
      removeVideo()
      return
    }
    samples.removeAll { $0.kind == .video && !handover.contains($0) }
    lastVideoPosition = nil
    lastCaptionVideo = nil
  }
  func piPHandoverVideo() -> [OwnedMedia] {
    guard let handover = pipHandover else { return [] }
    return samples.filter(handover.contains).sorted {
      CMTimeCompare(
        CMSampleBufferGetPresentationTimeStamp($0.sample),
        CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
    }
  }
  private var lastVideoPosition: MediaSourceStamp?
  private var lastAudioPosition: MediaSourceStamp?
  func sourceStamp(at clock: CMTime, kind: PlaybackTrack.Kind) -> MediaSourceStamp? {
    (samples.filter { $0.kind == kind }.compactMap(\.sourceStamp)
      + [kind == .video ? lastVideoPosition : lastAudioPosition].compactMap { $0 })
      .filter { $0.pts.valid && CMTimeCompare($0.pts.cmTime, clock) <= 0 }
      .max { CMTimeCompare($0.pts.cmTime, $1.pts.cmTime) < 0 }
  }
  private var lastCaptionVideo: CaptionVideoRecord?
  private(set) var peakBytes = 0
  private(set) var frozenVideoBytes = 0
  let maxFrames: Int
  let maxBytes: Int
  init(maxFrames: Int, maxBytes: Int) {
    self.maxFrames = maxFrames
    self.maxBytes = maxBytes
  }
  enum Admission {
    case available, full
    case impossible(PlaybackFailure)
  }
  private func reservedBytes(_ sample: OwnedMedia) -> Int {
    let (total, overflow) = sample.bytes.addingReportingOverflow(sample.audioCopyBytes)
    return overflow ? Int.max : total
  }
  var bytes: Int { samples.reduce(frozenVideoBytes) { $0 + reservedBytes($1) } }
  /// Matches the per-kind bounds `admission` applies, including the frozen video frame.
  func usage(_ kind: PlaybackTrack.Kind) -> (bytes: Int, frames: Int) {
    let frozen = kind == .video && frozenVideoBytes > 0
    return samples.reduce((frozen ? frozenVideoBytes : 0, frozen ? 1 : 0)) {
      $1.kind == kind ? ($0.0 + reservedBytes($1), $0.1 + 1) : $0
    }
  }
  mutating func reserveFrozenVideo(bytes: Int) {
    precondition(bytes >= 0 && bytes <= maxBytes)
    frozenVideoBytes = bytes
    peakBytes = max(peakBytes, self.bytes)
  }
  static func matches(_ sample: OwnedMedia, surfaceID: UInt32) -> Bool {
    guard sample.kind == .video, let image = CMSampleBufferGetImageBuffer(sample.sample),
      let surface = CVPixelBufferGetIOSurface(image)?.takeUnretainedValue()
    else { return false }
    return IOSurfaceGetID(surface) == surfaceID
  }
  func displayedVideo(on surfaceID: UInt32) -> DisplayedVideo? {
    guard let sample = Self.uniqueVideo(in: samples, on: surfaceID),
      let generation = sample.workerGeneration
    else { return nil }
    return DisplayedVideo(
      pts: CMSampleBufferGetPresentationTimeStamp(sample.sample),
      duration: CMSampleBufferGetDuration(sample.sample), generation: generation,
      nativeEpoch: sample.nativeEpoch, sampleID: sample.sampleID)
  }
  static func uniqueVideo(in samples: [OwnedMedia], on surfaceID: UInt32) -> OwnedMedia? {
    var match: OwnedMedia?
    for sample in samples where matches(sample, surfaceID: surfaceID) {
      guard match == nil else { return nil }
      match = sample
    }
    return match
  }
  mutating func trim(
    at position: CMTime, protecting surfaceID: UInt32? = nil,
    retainingDisplayLag displayLag: CMTime = .zero
  ) {
    if let handover = pipHandover, position.isNumeric,
      CMTimeCompare(position, handover.end) >= 0
    {
      pipHandover = nil
    }
    if position.isNumeric {
      lastVideoPosition = sourceStamp(at: position, kind: .video)
      lastAudioPosition = sourceStamp(at: position, kind: .audio)
    }
    let eligible = samples.compactMap(CaptionVideoRecord.init).filter {
      CMTimeCompare($0.pts, position) <= 0
    }
    if let latest = eligible.max(by: { CMTimeCompare($0.pts, $1.pts) < 0 }),
      lastCaptionVideo == nil || CMTimeCompare(latest.pts, lastCaptionVideo!.pts) >= 0
    {
      lastCaptionVideo = latest
    }
    let protected = surfaceID.flatMap { id in
      samples.first(where: { Self.matches($0, surfaceID: id) })
    }
    let displayedPTS = protected.map { CMSampleBufferGetPresentationTimeStamp($0.sample) }
    let lagBegin = CMTimeSubtract(position, displayLag)
    samples.removeAll {
      if $0 === protected { return false }
      let pts = CMSampleBufferGetPresentationTimeStamp($0.sample)
      let end = CMTimeAdd(pts, CMSampleBufferGetDuration($0.sample))
      // The renderer shows frames in order and can trail the clock, so a
      // frame after the observed one may still reach the screen.
      if $0.kind == .video, let displayedPTS, CMTimeCompare(pts, displayedPTS) >= 0,
        CMTimeCompare(end, lagBegin) > 0
      {
        return false
      }
      return end.isNumeric && CMTimeCompare(end, position) <= 0
    }
  }
  func admission(_ sample: OwnedMedia) -> Admission {
    if let failure = sample.audioCopyFailure { return .impossible(failure) }
    let reservation = reservedBytes(sample)
    guard reservation <= maxBytes else { return .impossible(.limit) }
    let lane = samples.filter { $0.kind == sample.kind }
    let frozenBytes = sample.kind == .video ? frozenVideoBytes : 0
    let frozenCount = frozenBytes > 0 ? 1 : 0
    guard reservation <= maxBytes - frozenBytes, frozenCount < maxFrames else {
      return .impossible(.limit)
    }
    let used = lane.reduce(frozenBytes) { $0 + reservedBytes($1) }
    return lane.count < maxFrames - frozenCount && reservation <= maxBytes - used
      ? .available : .full
  }
  mutating func append(_ sample: OwnedMedia) {
    samples.append(sample)
    peakBytes = max(peakBytes, bytes)
  }
  func currentVideo(
    at clock: CMTime, scope: PresentationScope, nativeEpoch: UInt64,
    trackID: PlaybackTrackID, videoRevision: UInt64,
    stationary: Bool
  ) -> OwnedMedia? {
    guard clock.isNumeric else { return nil }
    return samples.filter {
      guard
        Self.matchesVideo(
          $0, scope: scope, nativeEpoch: nativeEpoch,
          track: trackID, videoRevision: videoRevision)
      else { return false }
      let pts = CMSampleBufferGetPresentationTimeStamp($0.sample)
      if stationary { return pts.isNumeric && CMTimeCompare(pts, clock) <= 0 }
      return DisplayObservation.covers(
        clock, pts: pts, duration: CMSampleBufferGetDuration($0.sample))
    }.max {
      CMTimeCompare(
        CMSampleBufferGetPresentationTimeStamp($0.sample),
        CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
    }
  }
  func captionVideo(
    at position: CMTime, source: PlaybackSourceID, generation: UInt64, nativeEpoch: UInt64,
    videoRevision: UInt64
  ) -> CaptionVideoRecord? {
    (samples.compactMap(CaptionVideoRecord.init) + [lastCaptionVideo].compactMap { $0 }).filter {
      $0.source == source && $0.generation == generation && $0.nativeEpoch == nativeEpoch
        && $0.videoRevision == videoRevision && CMTimeCompare($0.pts, position) <= 0
    }.max { CMTimeCompare($0.pts, $1.pts) < 0 }
  }
  mutating func removeVideo() {
    pipHandover = nil
    captureAdmission = nil
    samples.removeAll { $0.kind == .video }
    lastVideoPosition = nil
    lastCaptionVideo = nil
  }
  mutating func removeAudio() {
    samples.removeAll { $0.kind == .audio }
    lastAudioPosition = nil
  }
  mutating func clear() {
    pipHandover = nil
    captureAdmission = nil
    lastVideoPosition = nil
    lastAudioPosition = nil
    samples.removeAll()
    lastCaptionVideo = nil
    peakBytes = frozenVideoBytes
  }
}

struct CaptionVideoRecord: Sendable {
  let geometry: CaptionVideoGeometry
  let source: PlaybackSourceID
  let generation: UInt64
  let nativeEpoch: UInt64
  let videoRevision: UInt64
  let pts: CMTime
  init?(_ media: OwnedMedia) {
    guard media.kind == .video, let geometry = media.captionGeometry,
      let generation = media.workerGeneration
    else { return nil }
    self.geometry = geometry
    source = media.trackID.sourceID
    self.generation = generation
    nativeEpoch = media.nativeEpoch
    videoRevision = media.videoRevision
    pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
  }
}
