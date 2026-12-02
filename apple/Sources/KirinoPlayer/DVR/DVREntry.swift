// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

struct DVREntryReceipt: Sendable {
  let historyGeneration, receiverGeneration: UInt64
  let sealed: Bool
}
struct CommittedDVREntry: Sendable {
  let source: PreparedSource
  let snapshot: DVRSnapshot
  let receipt: DVREntryReceipt
}
final class PreparedDVREntry: @unchecked Sendable {
  private let lock = NSLock()
  private var handle: OpaquePointer?
  private let source: PreparedSource
  private let snapshot: DVRSnapshot
  private let status: DVRStatus
  private let receiverGeneration: UInt64
  init(
    owner: DVRSession, input: LiveInputSession, scope: NativeDVRScope, position: DVRPosition,
    reception: DVRReceptionScope, receiverGeneration: UInt64, status: DVRStatus,
    retaining previous: PreparedSource? = nil
  ) throws {
    self.status = status
    self.receiverGeneration = receiverGeneration
    var request = position.native
    var detail = KirinoDVRFailureDetail()
    var ticket: OpaquePointer?
    let result = kirino_dvr_entry_prepare(scope.handle, &request, &ticket, &detail)
    try checkDVRResult(
      result, operation: .entry, stage: .entryPrepare, detail: detail, snapshot: status)
    let prepared = ticket!
    do {
      let view = kirino_dvr_entry_view(prepared)!.pointee
      kirino_dvr_snapshot_retain(view.snapshot)
      let snapshotOwner = NativeDVRSnapshot(handle: view.snapshot!, scope: scope)
      snapshot = try scope.copySnapshot(
        snapshotOwner, lifecycle: status.lifecycle, operation: .entry)
      kirino_dvr_reader_retain(view.reader)
      let reader = NativeDVRReader(handle: view.reader!, scope: scope)
      source = PreparedSource(
        dvr: DVRPlaybackSource(
          owner: owner, input: input, scope: scope, reader: reader,
          requested: position, accessPoint: DVRPosition(view.access_point),
          clock: DVRClockBinding(view.clock), reception: reception), retaining: previous)
      handle = prepared
    } catch {
      kirino_dvr_entry_release(prepared)
      throw error
    }
  }
  func commit() throws -> CommittedDVREntry {
    try lock.withLock {
      guard let handle else {
        throw DVRFailure.precondition(
          .operationInProgress, operation: .entry, stage: .entryCommit, status: status)
      }
      var result = KirinoDVREntryResult()
      var detail = KirinoDVRFailureDetail()
      let value = kirino_dvr_entry_commit(handle, &result, &detail)
      try checkDVRResult(
        value, operation: .entry, stage: .entryCommit, detail: detail, snapshot: status)
      kirino_dvr_reader_release(result.reader)
      kirino_dvr_snapshot_release(result.snapshot)
      kirino_dvr_entry_release(handle)
      self.handle = nil
      return CommittedDVREntry(
        source: source, snapshot: snapshot,
        receipt: .init(
          historyGeneration: result.history_generation, receiverGeneration: receiverGeneration,
          sealed: result.window.state == KIRINO_DVR_SEALED))
    }
  }
  func abortIfPrepared() {
    lock.withLock {
      if let handle {
        kirino_dvr_entry_release(handle)
        self.handle = nil
      }
    }
  }
  deinit { if let handle { kirino_dvr_entry_release(handle) } }
}
