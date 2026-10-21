// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

struct OutputHistory: Sendable {
  private(set) var samples: [OwnedMedia] = []
  private(set) var peakBytes = 0
  private(set) var frozenVideoBytes = 0
  let maxFrames: Int
  let maxBytes: Int
  enum Admission {
    case available, full
    case impossible(PlaybackFailure)
  }
  private func reservedBytes(_ sample: OwnedMedia) -> Int {
    let (total, overflow) = sample.bytes.addingReportingOverflow(sample.audioCopyBytes)
    return overflow ? Int.max : total
  }
  var bytes: Int { samples.reduce(frozenVideoBytes) { $0 + reservedBytes($1) } }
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
  mutating func trim(at position: CMTime, protecting surfaceID: UInt32? = nil) {
    let protected = surfaceID.flatMap { id in
      samples.first(where: { Self.matches($0, surfaceID: id) })
    }
    samples.removeAll {
      if $0 === protected { return false }
      let end = CMTimeAdd(
        CMSampleBufferGetPresentationTimeStamp($0.sample),
        CMSampleBufferGetDuration($0.sample))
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
  mutating func removeVideo() { samples.removeAll { $0.kind == .video } }
  mutating func removeAudio() { samples.removeAll { $0.kind == .audio } }
  mutating func clear() {
    samples.removeAll()
    peakBytes = frozenVideoBytes
  }
}
