// SPDX-License-Identifier: MPL-2.0
import CoreMedia

/// Effective byte limits and peak shared video reservations for the session.
public struct PlaybackStorageObservation: Sendable, Codable {
  public let pendingBytesLimit: Int
  public let retainedOutputBytesLimit: Int
  public let sharedVideoBytesLimit: Int
  public let peakSharedVideoBytes: Int?
}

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
  public let storage: PlaybackStorageObservation
  public let activeWorkers: Int
  public let diagnostics: Int
  public let limitsReached: Int
  public let rendererRate: Float
  public let rendererFailed: Bool
  public let rawDisplayedSurfaceID: UInt32?
  public let displayedSampleID: VideoSampleIdentity?
  public let observationStamp: VideoObservationStamp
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
  public let nativeProducedAudioBuffers: UInt64
  public let nativeProducedVideoFrames: UInt64
  public let nativeDiscardedVideoOffers: UInt64
  public let nativeInvalidData: UInt64
  public let nativeVideoOverflows: UInt64
  public let nativeVideoRecoveryLimits: UInt64
  public let droppedVideoFrames: Int
  public let expiredAudioBuffers: Int
  public let temporaryAudioMissingEpisodes: Int
  public let peakAudioStagingBytes: Int
  public let peakVideoStagingBytes: Int
  public let peakNativeAudioPacketBytes: Int
  public let peakNativeVideoPacketBytes: Int
  public let peakNativeAudioPacketCount: Int
  public let peakNativeVideoPacketCount: Int
  public let informationWork: InformationWorkStatistics
}

struct DisplayedVideo: Sendable {
  let pts: CMTime
  let duration: CMTime
  let generation: UInt64
  let nativeEpoch: UInt64
  let sampleID: VideoSampleIdentity?
}
