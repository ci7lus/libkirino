// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

struct MMTApplicationPresentationClock: @unchecked Sendable {
  let proof: NativeClockProof
  let correlation: NativeCorrelation
  let service: PlaybackServiceID
  let identity: PresentationIdentity
  let time: KirinoTime
  let paused: Bool
}
final class MMTApplicationPresentationSnapshot: @unchecked Sendable {
  let handle: OpaquePointer
  init(_ reception: MMTApplicationReception) throws {
    var result: OpaquePointer?
    let status = kirino_mmt_application_data_snapshot(reception.handle, &result)
    guard status == KIRINO_OK, let result else { throw MMTApplicationDataError(status) }
    handle = result
  }
  deinit { kirino_mmt_application_snapshot_release(handle) }
}
final class MMTApplicationNativeProjection: @unchecked Sendable {
  let handle: OpaquePointer
  init?(_ snapshot: MMTApplicationPresentationSnapshot, clock: MMTApplicationPresentationClock) {
    var result: OpaquePointer?
    let status = kirino_owned_clock_proof_mmt_application(
      clock.proof.handle, snapshot.handle,
      clock.correlation.handle, clock.service.native, clock.identity.trackID.native,
      clock.identity.nativeEpoch, clock.identity.scope.epoch, clock.time, &result)
    guard status == KIRINO_OK, let result else { return nil }
    handle = result
  }
  var view: KirinoMMTApplicationProjectionView {
    kirino_mmt_application_projection_view(handle)!.pointee
  }
  deinit { kirino_mmt_application_projection_release(handle) }
}
struct MMTApplicationEventPayload: @unchecked Sendable {
  let receipt: KirinoMMTApplicationSignalReceipt
  let dataEventID, messageID, messageVersion, type, timeMode: UInt8
  let groupID, rawMessageID: UInt16
  let timeValue: UInt64
  let privateData: Data
  init(_ v: KirinoMMTApplicationEventView) {
    receipt = v.receipt
    dataEventID = v.data_event_id
    messageID = v.message_id
    messageVersion = v.message_version
    type = v.type
    timeMode = v.time_mode
    groupID = v.group_id
    rawMessageID = v.raw_message_id
    timeValue = v.time_value
    privateData = v.private_data.data.map { Data(bytes: $0, count: v.private_data.size) } ?? Data()
  }
}
struct MMTApplicationPresentationStateCandidate: Sendable {
  let sequence: UInt64
  let activationMicroseconds: Int64
  let kind: MMTApplicationPresentationChange.Kind
  let state: MMTApplicationPresentationState
}
struct MMTApplicationPresentationEventCandidate: Sendable {
  let payload: MMTApplicationEventPayload
  let activationMicroseconds: Int64
  let targetMicroseconds: Int64?
  let unsupported: MMTApplicationUnsupportedSignal.Reason?
  var sequence: UInt64 { payload.receipt.incarnation }
}
struct MMTApplicationPresentationViewerCandidate: Sendable {
  let sequence: UInt64
  let activationMicroseconds: Int64
  let value: MMTViewerParticipation
}
struct MMTApplicationPresentationUnsupportedCandidate: Sendable {
  let sequence: UInt64
  let activationMicroseconds: Int64
  let value: MMTApplicationUnsupportedSignal
}
struct MMTApplicationPresentationFrame: Sendable {
  let epoch: UInt64
  let receiverSequence: UInt64
  let utcLowerMicroseconds: Int64
  var paused = false
  var latestState: MMTApplicationPresentationState?
  var states: [MMTApplicationPresentationStateCandidate] = []
  var events: [MMTApplicationPresentationEventCandidate] = []
  var evictedThrough: UInt64 = 0
  var projectedSequence: UInt64 = 0
  var viewers: [MMTApplicationPresentationViewerCandidate] = []
  var unsupported: [MMTApplicationPresentationUnsupportedCandidate] = []
  var projection: MMTApplicationNativeProjection?
  var resourceRevision: UInt64 = 0
}
