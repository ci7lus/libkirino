// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct TSWriteEnd: RawRepresentable, Sendable, Equatable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  public static let completed = Self(rawValue: KIRINO_TS_COMPLETED.rawValue)
  public static let finished = Self(rawValue: KIRINO_TS_FINISHED.rawValue)
  public static let cancelled = Self(rawValue: KIRINO_TS_CANCELLED.rawValue)
  public static let inputEnded = Self(rawValue: KIRINO_TS_INPUT_ENDED.rawValue)
  public static let inputFailed = Self(rawValue: KIRINO_TS_INPUT_FAILED.rawValue)
  public static let queueLimit = Self(rawValue: KIRINO_TS_QUEUE_LIMIT.rawValue)
  public static let openFailed = Self(rawValue: KIRINO_TS_OPEN_FAILED.rawValue)
  public static let writeFailed = Self(rawValue: KIRINO_TS_WRITE_FAILED.rawValue)
  public static let flushFailed = Self(rawValue: KIRINO_TS_FLUSH_FAILED.rawValue)
  public static let closeFailed = Self(rawValue: KIRINO_TS_CLOSE_FAILED.rawValue)
  public static let storageSyncFailed = Self(rawValue: KIRINO_TS_STORAGE_SYNC_FAILED.rawValue)
}
public struct TSSavedRange: Sendable {
  public let sourceID: PlaybackSourceID
  public let transportEpoch, beginOffset, endOffset: UInt64
  public let observedTime: DVRRange?
}
public struct TSWriteResult: Sendable {
  let owner: NativeWriteResult
  private var view: KirinoTSWriteResultView { kirino_ts_write_result_view(owner.handle)!.pointee }
  public var id: UInt64 { view.job_id }
  public var sourceObservation: AcquisitionIdentity { AcquisitionIdentity(view.source_observation) }
  public var recording: Bool { view.recording }
  public var liveEdge: Bool { view.live_edge }
  public var bootstrapReason: DVRReason { DVRReason(view.bootstrap_reason) }
  public var end: TSWriteEnd { TSWriteEnd(rawValue: view.end.rawValue) }
  public var destination: URL { URL(fileURLWithPath: String(cString: view.destination)) }
  /// Bytes ending on a whole packet: 188-byte TS, or a whole TLV packet for an MMT source.
  public var completePacketBytes: UInt64 { view.complete_packet_bytes }
  public var savedOriginalTLV: Bool { view.transport == KIRINO_DVR_TRANSPORT_TLV }
  public var fileSize: UInt64 { view.file_size }
  public var unsavedAcceptedBytes: UInt64 { view.unsaved_accepted_bytes }
  public var destinationCreated: Bool { view.destination_created }
  public var partialFile: Bool { view.partial_file }
  public var ioErrno: Int32 { view.io_errno }
  public var flushErrno: Int32 { view.flush_errno }
  public var closeErrno: Int32 { view.close_errno }
  public var syncErrno: Int32 { view.sync_errno }
  public var flushCompleted: Bool { view.flush_completed }
  public var closeCompleted: Bool { view.close_completed }
  public var storageSyncCompleted: Bool { view.storage_sync_completed }
  public var actualRange: DVRRange? { view.has_actual_range ? DVRRange(view.actual_range) : nil }
  public var savedRangeCount: Int { view.saved_range_count }
  public func savedRange(at index: Int) throws -> TSSavedRange {
    guard index >= 0, index < view.saved_range_count else {
      throw DVRFailure.precondition(.invalidRangeIndex, operation: .write, stage: .write)
    }
    let value = view.saved_ranges![index]
    return TSSavedRange(
      sourceID: .init(value: value.source.value), transportEpoch: value.transport_epoch,
      beginOffset: value.begin_offset, endOffset: value.end_offset,
      observedTime: value.has_observed_time ? DVRRange(value.observed_time) : nil)
  }
}
public actor TSWriteJob {
  private let native: NativeWriteJob
  nonisolated let recording: Bool
  private let completion: Task<TSWriteResult, Never>
  init(
    native: NativeWriteJob, recording: Bool,
    onCompletion: @escaping @Sendable () async -> Void
  ) {
    self.native = native
    self.recording = recording
    completion = Task.detached {
      await withCheckedContinuation { continuation in
        DispatchQueue.global().async {
          let status = kirino_ts_write_job_run(native.handle, nil)
          precondition(status == KIRINO_END)
          continuation.resume()
        }
      }
      var result: OpaquePointer?
      let status = kirino_ts_write_job_result(native.handle, &result, nil)
      precondition(status == KIRINO_OK)
      let value = TSWriteResult(owner: NativeWriteResult(handle: result!, scope: native.scope))
      await onCompletion()
      return value
    }
  }
  public func finish() throws {
    guard recording else {
      throw DVRFailure.precondition(.notRecording, operation: .write, stage: .write)
    }
    let status = kirino_ts_write_job_finish(native.handle, nil)
    if status != KIRINO_END { try checkDVRResult(status, operation: .write, stage: .write) }
  }
  public func cancel() { kirino_ts_write_job_cancel(native.handle) }
  public func result() async -> TSWriteResult { await completion.value }
}
