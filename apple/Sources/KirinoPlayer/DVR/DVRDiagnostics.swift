// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum DVROperation: Sendable, Equatable {
  case configuration, start, snapshot, resolve, entry, returnToLive, record, export
  case restart, feed, reader, write, cache, position, reserve, finish, cancel
}
public enum DVRFailureStage: Sendable, Equatable {
  case configuration, nativeCreate, captureAttach, snapshot, snapshotCopy, resolve, bindSource, feed
  case historyPacket, historyGap, readerCreate, readerRead, recordPrecondition, recordAttach,
    recordBind, recordCreate
  case exportCreate, reserve, finish, clear, returnToLive, position, write, cache
  case entryPrepare, entryCommit, entryRestore, restart
  case unknownNative(UInt32)
  init(_ value: KirinoDVRFailureStage) {
    switch value {
    case KIRINO_DVR_STAGE_CREATE: self = .nativeCreate
    case KIRINO_DVR_STAGE_SNAPSHOT: self = .snapshot
    case KIRINO_DVR_STAGE_RESOLVE: self = .resolve
    case KIRINO_DVR_STAGE_BIND: self = .bindSource
    case KIRINO_DVR_STAGE_FEED: self = .feed
    case KIRINO_DVR_STAGE_HISTORY_PACKET: self = .historyPacket
    case KIRINO_DVR_STAGE_HISTORY_GAP: self = .historyGap
    case KIRINO_DVR_STAGE_READER: self = .readerCreate
    case KIRINO_DVR_STAGE_RECORD: self = .recordCreate
    case KIRINO_DVR_STAGE_EXPORT: self = .exportCreate
    case KIRINO_DVR_STAGE_RESERVE: self = .reserve
    case KIRINO_DVR_STAGE_FINISH: self = .finish
    case KIRINO_DVR_STAGE_CLEAR: self = .clear
    case KIRINO_DVR_STAGE_RETURN: self = .returnToLive
    case KIRINO_DVR_STAGE_POSITION: self = .position
    case KIRINO_DVR_STAGE_WRITE: self = .write
    case KIRINO_DVR_STAGE_CACHE: self = .cache
    case KIRINO_DVR_STAGE_ENTRY_PREPARE: self = .entryPrepare
    case KIRINO_DVR_STAGE_ENTRY_COMMIT: self = .entryCommit
    case KIRINO_DVR_STAGE_RESTART: self = .restart
    default: self = .unknownNative(value.rawValue)
    }
  }
}
public struct DVRResourceKind: RawRepresentable, Sendable, Equatable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  public static let total = Self(rawValue: KIRINO_DVR_RESOURCE_TOTAL.rawValue)
  public static let history = Self(rawValue: KIRINO_DVR_RESOURCE_HISTORY.rawValue)
  public static let snapshot = Self(rawValue: KIRINO_DVR_RESOURCE_SNAPSHOT.rawValue)
  public static let index = Self(rawValue: KIRINO_DVR_RESOURCE_INDEX.rawValue)
  public static let readerCount = Self(rawValue: KIRINO_DVR_RESOURCE_READER_COUNT.rawValue)
  public static let readerBytes = Self(rawValue: KIRINO_DVR_RESOURCE_READER_BYTES.rawValue)
  public static let jobCount = Self(rawValue: KIRINO_DVR_RESOURCE_JOB_COUNT.rawValue)
  public static let exportPin = Self(rawValue: KIRINO_DVR_RESOURCE_EXPORT_PIN.rawValue)
  public static let writerQueue = Self(rawValue: KIRINO_DVR_RESOURCE_WRITER_QUEUE.rawValue)
  public static let inputTotal = Self(rawValue: KIRINO_DVR_RESOURCE_INPUT_TOTAL.rawValue)
  public static let captureQueue = Self(rawValue: KIRINO_DVR_RESOURCE_CAPTURE_QUEUE.rawValue)
  public static let systemAllocation = Self(
    rawValue: KIRINO_DVR_RESOURCE_SYSTEM_ALLOCATION.rawValue)
}
public enum DVRResourceUnit: Sendable, Equatable { case bytes, count }
public struct DVRResourceFailure: Sendable, Equatable {
  public let kind: DVRResourceKind
  public let unit: DVRResourceUnit
  public let requested, used, limit: UInt64
  init(
    kind: DVRResourceKind, unit: DVRResourceUnit = .bytes, requested: UInt64, used: UInt64,
    limit: UInt64
  ) {
    self.kind = kind
    self.unit = unit
    self.requested = requested
    self.used = used
    self.limit = limit
  }
  init(_ value: KirinoDVRResourceFailure) {
    self.init(
      kind: .init(rawValue: value.kind.rawValue),
      unit: value.unit == KIRINO_DVR_UNIT_COUNT ? .count : .bytes,
      requested: value.requested, used: value.used, limit: value.limit)
  }
}
public enum DVRInputFailureReason: Sendable, Equatable {
  case cancelled, ioError, unsupported, invalidRequest, notOpen, noMemory, sourceChanged,
    resourceLimit
  init(_ error: InputFailure) {
    switch error {
    case .cancelled: self = .cancelled
    case .ioError, .readerFellBehind: self = .ioError
    case .unsupported: self = .unsupported
    case .invalidRequest: self = .invalidRequest
    case .notOpen: self = .notOpen
    case .noMemory: self = .noMemory
    case .resourceLimit: self = .resourceLimit
    case .sourceChanged: self = .sourceChanged
    }
  }
}
public enum DVRPreconditionFailure: Sendable, Equatable {
  case invalidConfiguration, notIdle, notReceiving, notRecording, invalidRangeIndex, missingInput,
    invalidDestination
  case operationInProgress, recoveryRequired, recordingsDraining, historyInUse
  case inputRecreationRequired, terminalState, unavailable
}
public enum DVRFailureCause: Sendable, Equatable {
  case precondition(DVRPreconditionFailure)
  case native(status: Int32, reason: DVRReason?)
  case input(DVRInputFailureReason)
  case cancelled
}
public enum DVRFailureKind: Sendable, Equatable {
  case invalidConfiguration, invalidOperation, limit, noMemory, unavailable, cancelled, inputFailed,
    rejected
}
public struct DVRMemoryStatus: Sendable, Equatable {
  public let usedBytes, reservedBytes, peakBytes: UInt64
}
public struct DVRNativeFailure: Sendable, Equatable {
  public let stage: DVRFailureStage
  public let nativeStatus: Int32
  public let reason: DVRReason?
  public let resource: DVRResourceFailure?
  init(_ detail: KirinoDVRFailureDetail) {
    stage = DVRFailureStage(detail.stage)
    nativeStatus = Int32(detail.native_status.rawValue)
    reason = detail.has_reason ? DVRReason(detail.reason) : nil
    resource = detail.has_resource ? DVRResourceFailure(detail.resource) : nil
  }
}
public struct DVRHistoryEnd: Sendable, Equatable {
  public enum Cause: Sendable, Equatable {
    case futureLimit
    case capacityLimit(DVRResourceFailure)
    case failure(DVRNativeFailure)
  }
  public let dvrID, receptionID, connectionRevision, revision, offset: UInt64
  public let cause: Cause
  init?(_ value: KirinoDVRHistoryEnd) {
    guard value.kind != KIRINO_DVR_HISTORY_NONE else { return nil }
    dvrID = value.dvr_id
    receptionID = value.reception_id
    connectionRevision = value.connection_revision
    revision = value.event_revision
    offset = value.offset
    switch value.kind {
    case KIRINO_DVR_HISTORY_FUTURE_LIMIT: cause = .futureLimit
    case KIRINO_DVR_HISTORY_CAPACITY_LIMIT: cause = .capacityLimit(.init(value.detail.resource))
    default: cause = .failure(.init(value.detail))
    }
  }
}
public struct DVRReceiveEnd: Sendable, Equatable {
  public enum Cause: Sendable, Equatable {
    case inputEnded
    case inputFailure(DVRInputFailureReason, DVRResourceFailure?)
    case nativeFeed(DVRNativeFailure)
    case windowSealed(DVRHistoryEnd?)
    case cancelled
  }
  public let scopeID, receiverGeneration, receptionID, connectionRevision: UInt64
  public let cause: Cause
}
public enum DVRRecordingAvailability: Sendable, Equatable {
  case canAttempt
  case requiresRecovery(DVRPreconditionFailure)
  case blocked(DVRPreconditionFailure)
}
/// What the history retains, chosen from the first received bytes.
public enum DVRHistoryTransport: Sendable, Equatable {
  /// Normalized 188-byte TS packets.
  case ts
  /// Complete raw TLV packets carrying MMT.
  case tlv
}
public struct DVRStatus: Sendable, Equatable {
  public let lifecycle: DVRLifecycle
  /// Nil until the first received bytes identify the transport.
  public let transport: DVRHistoryTransport?
  public let captureActive: Bool
  public let dvrID: UInt64?
  public let sourceID, rawSourceID: PlaybackSourceID?
  public let receptionID, connectionRevision: UInt64?
  public let window: DVRWindowState
  public let reason: DVRReason
  public let memory: DVRMemoryStatus
  public let readerCount, jobCount, snapshotBytes, readerBytes, exportPinBytes: UInt64
  public let inputFinished: Bool
  public let lastReceiveEnd: DVRReceiveEnd?
  public let lastHistoryEnd: DVRHistoryEnd?
  public let recordingAvailability: DVRRecordingAvailability
  init(
    native: KirinoDVRStatus?, lifecycle: DVRLifecycle, captureActive: Bool,
    lastReceiveEnd: DVRReceiveEnd?, requiresRecovery: Bool = false,
    explicitlyFinished: Bool = false, inputRecreationRequired: Bool = false
  ) {
    self.lifecycle = lifecycle
    self.captureActive = captureActive
    self.lastReceiveEnd = lastReceiveEnd
    dvrID = native?.dvr_id
    sourceID = native.map { .init(value: $0.source.value) }
    transport = native.flatMap {
      !$0.transport_identified ? nil : $0.transport == KIRINO_DVR_TRANSPORT_TLV ? .tlv : .ts
    }
    rawSourceID = native.flatMap {
      $0.raw_source.value == 0 ? nil : .init(value: $0.raw_source.value)
    }
    receptionID = native.flatMap { $0.reception_id == 0 ? nil : $0.reception_id }
    connectionRevision = native.flatMap {
      $0.connection_revision == 0 ? nil : $0.connection_revision
    }
    window =
      native?.window.state == KIRINO_DVR_SEALED
      ? .sealed : native?.window.state == KIRINO_DVR_ACTIVE ? .active : .rolling
    reason = native.map { DVRReason($0.reason) } ?? .disabled
    memory = .init(
      usedBytes: native?.memory.used_bytes ?? 0, reservedBytes: native?.memory.reserved_bytes ?? 0,
      peakBytes: native?.memory.peak_bytes ?? 0)
    readerCount = native?.reader_count ?? 0
    jobCount = native?.job_count ?? 0
    snapshotBytes = native?.snapshot_bytes ?? 0
    readerBytes = native?.reader_bytes ?? 0
    exportPinBytes = native?.export_pin_bytes ?? 0
    inputFinished = native?.finished ?? false
    lastHistoryEnd = native.flatMap { DVRHistoryEnd($0.last_history_end) }
    if inputRecreationRequired, !explicitlyFinished, lifecycle != .cancelled,
      lifecycle != .cancelling, lifecycle != .finishing
    {
      recordingAvailability = .blocked(.inputRecreationRequired)
      return
    }
    switch lifecycle {
    case .receiving:
      recordingAvailability =
        requiresRecovery || inputFinished ? .requiresRecovery(.recoveryRequired) : .canAttempt
    case .failed: recordingAvailability = .requiresRecovery(.recoveryRequired)
    case .finished:
      recordingAvailability =
        explicitlyFinished ? .blocked(.terminalState) : .requiresRecovery(.recoveryRequired)
    case .idle, .starting: recordingAvailability = .blocked(.notReceiving)
    case .finishing, .cancelling, .cancelled: recordingAvailability = .blocked(.terminalState)
    }
  }
}
public struct DVRRestorationFailure: Sendable, Equatable {
  public let cause: DVRFailureCause
  public let stage: DVRFailureStage
  public let status: DVRStatus?
}
public enum DVRInputTermination: Sendable, Equatable {
  case ended(connectionRevision: UInt64)
  case failed(connectionRevision: UInt64, reason: DVRInputFailureReason)
}
public enum DVRReceptionRestartResult: Sendable {
  case alreadyReceiving(DVRStatus)
  case restarted(previousDVRID: UInt64?, status: DVRStatus)
}
public struct DVRFailureContext: Sendable, Equatable {
  public let operation: DVROperation
  public let stage: DVRFailureStage
  public let cause: DVRFailureCause
  public let status: DVRStatus?
  public let resource: DVRResourceFailure?
  public let restorationFailure: DVRRestorationFailure?
  public let inputTermination: DVRInputTermination?
  init(
    operation: DVROperation, stage: DVRFailureStage, cause: DVRFailureCause,
    status: DVRStatus? = nil, resource: DVRResourceFailure? = nil,
    restorationFailure: DVRRestorationFailure? = nil, inputTermination: DVRInputTermination? = nil
  ) {
    self.operation = operation
    self.stage = stage
    self.cause = cause
    self.status = status
    self.resource = resource
    self.restorationFailure = restorationFailure
    self.inputTermination = inputTermination
  }
}
public struct DVRFailure: Error, Sendable, Equatable {
  public let context: DVRFailureContext
  public var kind: DVRFailureKind {
    switch context.cause {
    case .cancelled: return .cancelled
    case .precondition(.invalidConfiguration): return .invalidConfiguration
    case .precondition(.unavailable), .precondition(.missingInput),
      .precondition(.inputRecreationRequired):
      return .unavailable
    case .precondition: return .invalidOperation
    case .input(.cancelled): return .cancelled
    case .input(.noMemory): return context.resource == nil ? .noMemory : .limit
    case .input: return .inputFailed
    case .native(let status, let reason):
      switch status {
      case Int32(KIRINO_LIMIT.rawValue): return .limit
      case Int32(KIRINO_NO_MEMORY.rawValue): return .noMemory
      case Int32(KIRINO_CANCELLED.rawValue): return .cancelled
      case Int32(KIRINO_INVALID_DATA.rawValue): return .invalidOperation
      case Int32(KIRINO_OK.rawValue):
        if reason == DVRReason(KIRINO_DVR_LIMIT) { return .limit }
        return reason == nil ? .unavailable : .rejected
      default: return .unavailable
      }
    }
  }
  static func precondition(
    _ code: DVRPreconditionFailure, operation: DVROperation,
    stage: DVRFailureStage, status: DVRStatus? = nil
  ) -> Self {
    .init(
      context: .init(operation: operation, stage: stage, cause: .precondition(code), status: status)
    )
  }
  static func rejected(
    _ reason: DVRReason, operation: DVROperation, stage: DVRFailureStage,
    status: DVRStatus? = nil, history: DVRHistoryEnd? = nil,
    nativeStatus: Int32 = 0
  ) -> Self {
    let matchingHistory =
      history
      ?? status.flatMap { status -> DVRHistoryEnd? in
        guard let end = status.lastHistoryEnd, end.dvrID == status.dvrID,
          end.receptionID == (status.receptionID ?? 0),
          end.connectionRevision == (status.connectionRevision ?? 0)
        else { return nil }
        return end
      }
    var failureStatus = nativeStatus
    var resource: DVRResourceFailure?
    switch matchingHistory?.cause {
    case .capacityLimit(let capacity) where reason == DVRReason(KIRINO_DVR_LIMIT):
      failureStatus = Int32(KIRINO_LIMIT.rawValue)
      resource = capacity
    case .failure(let detail) where detail.reason == reason:
      failureStatus = detail.nativeStatus
      resource = detail.resource
    default: break
    }
    return .init(
      context: .init(
        operation: operation, stage: stage,
        cause: .native(status: failureStatus, reason: reason), status: status, resource: resource))
  }
  static func cancelled(operation: DVROperation, stage: DVRFailureStage, status: DVRStatus? = nil)
    -> Self
  {
    .init(context: .init(operation: operation, stage: stage, cause: .cancelled, status: status))
  }
  func with(status: DVRStatus, operation: DVROperation? = nil, stage: DVRFailureStage? = nil)
    -> Self
  {
    .init(
      context: .init(
        operation: operation ?? context.operation, stage: stage ?? context.stage,
        cause: context.cause,
        status: status, resource: context.resource, restorationFailure: context.restorationFailure,
        inputTermination: context.inputTermination))
  }
}
func checkDVRResult(
  _ status: KirinoStatus, operation: DVROperation, stage: DVRFailureStage,
  detail: KirinoDVRFailureDetail = .init(), snapshot: DVRStatus? = nil
) throws {
  let native = status == KIRINO_OK ? detail.native_status : status
  guard native != KIRINO_OK else { return }
  throw DVRFailure(
    context: .init(
      operation: operation, stage: stage,
      cause: .native(
        status: Int32(native.rawValue), reason: detail.has_reason ? DVRReason(detail.reason) : nil),
      status: snapshot, resource: detail.has_resource ? .init(detail.resource) : nil))
}
