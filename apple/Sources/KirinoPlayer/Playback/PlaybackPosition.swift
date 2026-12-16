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
    case timeSeekUnavailable, byteSeekUnavailable, unrepresentable, unsupportedFormat,
      approximationUnavailable
  }
  case available
  case unavailable(Reason)
}
public struct PlaybackSeekCapabilities: Sendable, Equatable {
  public let elapsed, byteFraction, exactElapsed: PlaybackSeekCapability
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
  /// Raw file bytes retained by the HTTP TS recording cache, if any.
  /// A seek inside this range may still need an HTTP request.
  public internal(set) var recordingCacheByteRange: Range<UInt64>? = nil
  public let recordingStart: RecordingStartInformation
  public let seekCapabilities: PlaybackSeekCapabilities
  public internal(set) var knownTimeRange: SeekTimeRange? = nil
}

public struct ByteSeekResult: Sendable, Equatable {
  public let requestedFraction: Double
  public let requestedOffset: UInt64
  public let actual: PlaybackPositionSnapshot
}
func byteSeekOffset(fraction: Double, length: UInt64) throws -> UInt64 {
  guard fraction.isFinite, fraction >= 0, fraction <= 1, length > 0 else {
    throw PlaybackFailure.invalidValue
  }
  guard length <= UInt64(Int64.max) else { throw PlaybackFailure.unsupported }
  if fraction == 1 { return length }
  let value = (fraction * Double(length)).rounded(.down)
  if value >= Double(length) { return length - 1 }
  return min(UInt64(value), length - 1)
}
