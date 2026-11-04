// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct RecordingStartInformation: Sendable, Equatable {
  public enum State: UInt32, Sendable { case unobserved, pending, estimated, unavailable }
  public enum Precision: UInt32, Sendable { case unknown, bounded, degraded }
  public enum Reliability: UInt32, Sendable {
    case none, headVerified, continuityAssumed, continuityContradicted
  }
  public enum Reason: UInt32, Sendable {
    case none, noUTCAnchor, originPending, mappingPending, headMissing, continuityLost,
      evidenceEvicted, conflict, limit, sourceChanged
  }
  public let estimatedDate, lowerBound, upperBound: Date?
  public let state: State
  public let precision: Precision
  public let reason: Reason
  public let reliability: Reliability
  public let sourceID: PlaybackSourceID?
  public let serviceID: PlaybackServiceID?
  public let transport: ServiceTransport
  public let revision, originIdentity, continuityIdentity: UInt64
  public let headCoverage: Bool
  public let mediaOrigin: PlaybackTime?
  public let anchorResolution: PlaybackTime?
  public let anchorOffset: UInt64?
  public static let unobserved = RecordingStartInformation(KirinoRecordingOriginView())
  init(_ v: KirinoRecordingOriginView, storage: InformationStorage? = nil) {
    transport = ServiceTransport(v.transport, storage: storage)
    func date(_ t: KirinoTime) -> Date? {
      guard t.valid, t.timescale > 0, t.epoch == 0 else { return nil }
      return Date(timeIntervalSince1970: Double(t.value) / Double(t.timescale))
    }
    estimatedDate = date(v.estimated_utc)
    lowerBound = date(v.lower_utc)
    upperBound = date(v.upper_utc)
    state = State(rawValue: v.state.rawValue) ?? .unavailable
    precision = Precision(rawValue: v.precision.rawValue) ?? .unknown
    reason = Reason(rawValue: v.reason.rawValue) ?? .conflict
    reliability = Reliability(rawValue: v.reliability.rawValue) ?? .continuityContradicted
    sourceID = v.source.value == 0 ? nil : PlaybackSourceID(value: v.source.value)
    serviceID = v.service.value == 0 ? nil : PlaybackServiceID(v.service)
    revision = v.revision
    originIdentity = v.origin_identity
    continuityIdentity = v.continuity_identity
    headCoverage = v.head_coverage
    mediaOrigin = v.media_origin.valid ? PlaybackTime(v.media_origin) : nil
    anchorResolution = v.anchor_resolution.valid ? PlaybackTime(v.anchor_resolution) : nil
    anchorOffset = v.has_anchor ? v.first_anchor_offset : nil
  }
}
