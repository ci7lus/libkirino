// SPDX-License-Identifier: MPL-2.0
import CoreMedia

struct OutputHistory {
  private(set) var samples: [OwnedMedia] = []
  private(set) var peakBytes = 0
  let maxFrames: Int
  let maxBytes: Int
  var bytes: Int { samples.reduce(0) { $0 + $1.bytes } }
  mutating func trim(at position: CMTime) {
    samples.removeAll {
      let end = CMTimeAdd(
        CMSampleBufferGetPresentationTimeStamp($0.sample), CMSampleBufferGetDuration($0.sample))
      return end.isNumeric && CMTimeCompare(end, position) <= 0
    }
  }
  func canAppend(_ sample: OwnedMedia) -> Bool {
    samples.count < maxFrames && sample.bytes <= maxBytes - bytes
  }
  mutating func append(_ sample: OwnedMedia) {
    samples.append(sample)
    peakBytes = max(peakBytes, bytes)
  }
  mutating func removeAudio() { samples.removeAll { $0.kind == .audio } }
  mutating func clear() {
    samples.removeAll()
    peakBytes = 0
  }
}
