// SPDX-License-Identifier: MPL-2.0
import Foundation

public struct PlaybackBytePosition: Sendable, Equatable {
  public enum Basis: Sendable { case sample, heldSample, endOfInput }
  public let offset: UInt64
  public let length: UInt64?
  public let fraction: Double?
  public let basis: Basis
}
public enum PlaybackSeekCapability: Sendable, Equatable {
  public enum Reason: Sendable {
    case notPrepared, liveInput, outputsDisabled, originUnknown, lengthUnknown, emptyInput
    case timeSeekUnavailable, byteSeekUnavailable, unrepresentable, unsupportedFormat
  }
  case available
  case unavailable(Reason)
}
public struct PlaybackSeekCapabilities: Sendable, Equatable {
  public let elapsed, byteFraction: PlaybackSeekCapability
}
public struct PlaybackPositionSnapshot: Sendable, Equatable {
  public let sourceID: PlaybackSourceID?
  public let generation, epoch: UInt64
  public internal(set) var revision: UInt64
  public let state: PlaybackState
  public let mediaTime: PlaybackTime
  public let elapsed: PlaybackTime?
  public let recordingTime: RecordingTimeInformation?
  public let timeFraction: Double?
  public let bytePosition: PlaybackBytePosition?
  public let recordingStart: RecordingStartInformation
  public let seekCapabilities: PlaybackSeekCapabilities
}
public enum PlaybackPositionSubscriptionError: Error, Sendable { case subscriberLimit }
