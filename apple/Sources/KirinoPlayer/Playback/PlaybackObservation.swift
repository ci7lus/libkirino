// SPDX-License-Identifier: MPL-2.0
import CoreMedia

public struct PlaybackObservation: Sendable, Codable {
  public let state: PlaybackState
  public let generation: UInt64
  public let epoch: UInt64
  public let nativeEpoch: UInt64?
  public let position: PlaybackTime
  public let videoFrames: Int
  public let audioSamples: Int
  public let nonfiniteAudioSamples: UInt64
  public let peakPendingBytes: Int
  public let retainedOutputBytes: Int
  public let peakRetainedOutputBytes: Int
  public let activeWorkers: Int
  public let diagnostics: Int
  public let limitsReached: Int
  public let videoWasDisplayed: Bool
  public let displayedVideoPTS: PlaybackTime?
  public let displayedVideoDuration: PlaybackTime?
  public let displayedWorkerGeneration: UInt64?
  public let displayedNativeEpoch: UInt64?
  public let audioCoversClock: Bool
  public let presentationFrozen: Bool
  public let displayedSourceID: PlaybackSourceID?
  public let pendingMediaBytes: Int
  public let retainedAudioBytes: Int
}

struct DisplayedVideo: Sendable {
  let pts: CMTime
  let duration: CMTime
  let generation: UInt64
  let nativeEpoch: UInt64
}
