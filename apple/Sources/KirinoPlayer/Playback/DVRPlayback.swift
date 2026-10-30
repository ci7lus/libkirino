import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct DVRSeekResult: Sendable {
  public let requested, accessPoint, actual: DVRPosition
  public let presentationEpoch: UInt64
}
public struct DVRPresentedSourcePosition: @unchecked Sendable {
  let native: KirinoDVRSourcePosition
  public let presentationTime: PlaybackTime?
  public var receptionID: UInt64 { native.reception_id }
  public var connectionRevision: UInt64 { native.connection_revision }
  public var rawObservation: AcquisitionIdentity { AcquisitionIdentity(native.raw_observation) }
  public var tsServiceID: UInt16 { native.ts_service_id }
  public var pesOffset: UInt64 { native.pes_offset }
  public var rawPTS90k: UInt64 { native.raw_pts90k }
  init(_ native: KirinoDVRSourcePosition, presentationTime: PlaybackTime?) {
    self.native = native
    self.presentationTime = presentationTime
  }
}
struct DVRReceptionScope: Sendable {
  let receptionID, connectionRevision: UInt64
}
struct DVRPlaybackSource: Sendable {
  let owner: DVRSession
  let input: LiveInputSession
  let scope: NativeDVRScope
  let reader: NativeDVRReader
  let requested, accessPoint: DVRPosition
  let clock: DVRClockBinding
  let reception: DVRReceptionScope
  func open() throws -> OpenedInput {
    let driver = try DVRInput(reader: reader)
    let analysis = try NativeAnalysis(
      identity: scope.identity, service: .ts(serviceID: clock.native.ts_service_id))
    return OpenedInput(
      driver: driver, identity: scope.identity, analysis: analysis,
      identityEvidence: .init(confidence: .verified, basis: .none),
      connection: reception.connectionRevision, isPrimary: true, dvrClock: clock)
  }
}
