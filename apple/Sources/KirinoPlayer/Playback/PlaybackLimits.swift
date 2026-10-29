// SPDX-License-Identifier: MPL-2.0
struct PlaybackLimits: Sendable {
  let maxCaptionDocumentBytes, maxCaptionSnapshots, maxCaptionImageBytes, maxCaptionImages: Int
  let maxPiPInFlight = 2
  let maxPiPPending = 1
  let maxPiPYUVBytes = 64 * 1024 * 1024
  let maxPiPRetainedFrames = 8
  let maxCaptionGPUBytes = 128 * 1024 * 1024
  let maxMediaBytes: Int
  let maxPendingMedia = 32
  var pendingBytesPerKind: Int { maxPendingBytes / 2 }
  func pendingCount(_ kind: PlaybackTrack.Kind) -> Int { kind == .audio ? 127 : 31 }
  let maxPendingBytes: Int
  let inputBufferBytes = 64 * 1024
  let maxPrepareBytes: UInt64 = 16 * 1024 * 1024
  let maxRecoveryBytes: UInt64
  let maxPrepareMilliseconds: UInt32
  let maxRecoveryMilliseconds: UInt32
  let maxKDFrames = 8
  let maxKDBytes = 128 * 1024 * 1024
  let monitorMilliseconds = 10
  let maxRetainedOutputFrames: Int
  let maxRetainedOutputBytes: Int
  var maxScaledVideoFrames: Int {
    maxRetainedOutputFrames + maxPendingMedia + maxPiPInFlight + maxPiPPending + 4
  }
  var maxScaledVideoLiveBytes: Int { maxRetainedOutputBytes + pendingBytesPerKind }
  var maxScaledVideoCacheBytes: Int { 2 * maxMediaBytes }
  let seekPrerollMilliseconds: UInt32 = 2000
  init(connectionTimeout: Duration) {
    precondition(
      connectionTimeout >= .milliseconds(1)
        && connectionTimeout <= .milliseconds(Int64(UInt32.max)))
    let parts = connectionTimeout.components
    let milliseconds =
      parts.seconds * 1000
      + parts.attoseconds / 1_000_000_000_000_000
      + (parts.attoseconds % 1_000_000_000_000_000 == 0 ? 0 : 1)
    self.init(maxPrepareMilliseconds: UInt32(milliseconds))
  }
  init(
    maxCaptionDocumentBytes: Int = 16 * 1024 * 1024, maxCaptionSnapshots: Int = 32,
    maxCaptionImageBytes: Int = 512 * 1024 * 1024, maxCaptionImages: Int = 32,
    maxMediaBytes: Int = 32 * 1024 * 1024, maxPendingBytes: Int = 64 * 1024 * 1024,
    maxPrepareMilliseconds: UInt32 = 60000, maxRecoveryMilliseconds: UInt32 = 5000,
    maxRecoveryBytes: UInt64 = 8 * 1024 * 1024,
    maxRetainedOutputFrames: Int = 256, maxRetainedOutputBytes: Int = 64 * 1024 * 1024
  ) {
    precondition(
      maxCaptionDocumentBytes > 0 && maxCaptionSnapshots > 0 && maxCaptionImageBytes > 0
        && maxCaptionImages > 0)
    self.maxCaptionDocumentBytes = maxCaptionDocumentBytes
    self.maxCaptionSnapshots = maxCaptionSnapshots
    self.maxCaptionImageBytes = maxCaptionImageBytes
    self.maxCaptionImages = maxCaptionImages
    precondition(maxMediaBytes > 0 && maxMediaBytes <= Int.max / 2)
    precondition(maxPendingBytes >= 2 * maxMediaBytes)
    self.maxMediaBytes = maxMediaBytes
    self.maxPendingBytes = maxPendingBytes
    precondition(maxRetainedOutputFrames > 0 && maxRetainedOutputBytes >= maxMediaBytes)
    self.maxRetainedOutputFrames = maxRetainedOutputFrames
    self.maxRetainedOutputBytes = maxRetainedOutputBytes
    precondition(maxPrepareMilliseconds > 0 && maxRecoveryMilliseconds > 0)
    self.maxPrepareMilliseconds = maxPrepareMilliseconds
    self.maxRecoveryMilliseconds = maxRecoveryMilliseconds
    precondition(maxRecoveryBytes > 0)
    self.maxRecoveryBytes = maxRecoveryBytes
  }
}
