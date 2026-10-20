// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

struct OutputHistory: Sendable {
  private(set) var samples: [OwnedMedia] = []
  private(set) var peakBytes = 0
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
  var bytes: Int { samples.reduce(0) { $0 + reservedBytes($1) } }
  static func matches(_ sample: OwnedMedia, surfaceID: UInt32) -> Bool {
    guard sample.kind == .video, let image = CMSampleBufferGetImageBuffer(sample.sample),
      let surface = CVPixelBufferGetIOSurface(image)?.takeUnretainedValue()
    else { return false }
    return IOSurfaceGetID(surface) == surfaceID
  }
  func displayedVideo(on surfaceID: UInt32) -> DisplayedVideo? {
    guard let sample = samples.first(where: { Self.matches($0, surfaceID: surfaceID) }),
      let image = CMSampleBufferGetImageBuffer(sample.sample),
      let metadata = CVBufferCopyAttachment(
        image, "org.libkirino.presentation" as CFString, nil)
        as? [String: NSNumber],
      let generation = metadata["workerGeneration"]?.uint64Value
    else { return nil }
    return DisplayedVideo(
      pts: CMSampleBufferGetPresentationTimeStamp(sample.sample),
      duration: CMSampleBufferGetDuration(sample.sample), generation: generation,
      nativeEpoch: sample.nativeEpoch)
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
    return samples.count < maxFrames && reservation <= maxBytes - bytes ? .available : .full
  }
  mutating func append(_ sample: OwnedMedia) {
    samples.append(sample)
    peakBytes = max(peakBytes, bytes)
  }
  mutating func removeVideo() { samples.removeAll { $0.kind == .video } }
  mutating func removeAudio() { samples.removeAll { $0.kind == .audio } }
  mutating func clear() {
    samples.removeAll()
    peakBytes = 0
  }
}
