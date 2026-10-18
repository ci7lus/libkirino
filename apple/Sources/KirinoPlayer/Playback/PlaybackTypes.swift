// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

public enum PlaybackState: Sendable, Equatable, Codable {
  case idle, preparing, ready, playing, paused, buffering, ended, failed
}
public enum DualMonoSelection: Sendable, Equatable {
  case `default`, main, sub
}
public struct PlaybackTime: Sendable, Equatable, Codable {
  public let value: Int64
  public let timescale: Int32
  public let epoch: UInt64
  public let valid: Bool
  public init(value: Int64, timescale: Int32, epoch: UInt64 = 0, valid: Bool = true) {
    self.value = value
    self.timescale = timescale
    self.epoch = epoch
    self.valid = valid && timescale > 0
  }
  var cmTime: CMTime { valid ? CMTime(value: value, timescale: timescale) : .invalid }
  init(_ time: CMTime, epoch: UInt64) {
    self.init(value: time.value, timescale: time.timescale, epoch: epoch, valid: time.isNumeric)
  }
}
public struct PlaybackTrack: Sendable, Equatable {
  public enum Kind: Sendable, Equatable { case video, audio, caption }
  public enum Codec: Sendable, Equatable { case unknown, mpeg2, h264, aac, b24 }
  public let id: Int32
  public let kind: Kind
  public let codec: Codec
}
public struct PlaybackCatalog: Sendable, Equatable {
  public let serviceID: UInt16
  public let tracks: [PlaybackTrack]
  public let capabilities: InputCapabilitySnapshot
  public var sourceID: PlaybackSourceID { capabilities.sourceID }
  public var finite: Bool { capabilities.finite }
  public var seekable: Bool { capabilities.timeSeek == .available }
  public var byteLength: UInt64? { capabilities.byteLength }
}
public enum PlaybackFailure: Error, Sendable, Equatable {
  case cancelled, unavailableService, unsupported, invalidState, invalidValue, sourceChanged
  case failed(code: Int32)
  case limit
}
public struct SeekResult: Sendable, Equatable {
  public let requested: PlaybackTime
  public let actual: PlaybackTime
}
public struct PlaybackDiagnostic: Sendable, Equatable {
  public let code: Int32
  public let recoverable: Bool
  public let limitReached: Bool
}
public enum PlaybackEvent: Sendable, Equatable {
  case state(PlaybackState)
  case catalog(PlaybackCatalog)
  case capabilities(InputCapabilitySnapshot)
  case diagnostic(PlaybackDiagnostic)
  case position(PlaybackTime)
}

final class OwnedMedia: @unchecked Sendable {
  let sample: CMSampleBuffer
  let kind: PlaybackTrack.Kind
  let trackID: Int32
  let nativeEpoch: UInt64
  let formatID: UInt64
  let bytes: Int
  let audioRevision: UInt64
  init(
    sample: CMSampleBuffer, kind: PlaybackTrack.Kind, trackID: Int32, nativeEpoch: UInt64,
    formatID: UInt64, bytes: Int, audioRevision: UInt64 = 0
  ) {
    self.sample = sample
    self.kind = kind
    self.trackID = trackID
    self.nativeEpoch = nativeEpoch
    self.formatID = formatID
    self.bytes = bytes
    self.audioRevision = audioRevision
  }
}

struct AudioSelectionCommand: Sendable, Equatable {
  let trackID: Int32
  let dualMono: DualMonoSelection
  let revision: UInt64
}

enum WorkerEvent: Sendable {
  case captions(CaptionTimeline?, generation: UInt64)
  case catalog(PlaybackCatalog, generation: UInt64)
  case capabilities(InputCapabilitySnapshot, generation: UInt64)
  case media(OwnedMedia, generation: UInt64)
  case diagnostic(PlaybackDiagnostic, generation: UInt64)
  case failed(PlaybackFailure, generation: UInt64)
  case ended(generation: UInt64)
  var generation: UInt64 {
    switch self {
    case .captions(_, let generation), .catalog(_, let generation),
      .capabilities(_, let generation), .media(_, let generation),
      .diagnostic(_, let generation),
      .failed(_, let generation), .ended(let generation):
      generation
    }
  }
}
