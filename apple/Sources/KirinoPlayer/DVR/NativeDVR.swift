// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeDVRScope: @unchecked Sendable {
  let handle: OpaquePointer
  let identity: SourceIdentity
  private let reservation: LiveInputReservation
  init(configuration: DVRConfiguration, input: LiveInputSession) throws {
    reservation = try input.budget.reserveForDVR(
      configuration.resourceLimits.maxTotalBytes, resident: false, operation: .start,
      stage: .nativeCreate)
    var limits = try configuration.native
    var value: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    let result = kirino_dvr_create(nil, &limits, &value, &detail)
    try checkDVRResult(result, operation: .start, stage: .nativeCreate, detail: detail)
    guard let value, let identity = kirino_dvr_identity(value) else {
      throw DVRFailure.precondition(.unavailable, operation: .start, stage: .nativeCreate)
    }
    handle = value
    self.identity = SourceIdentity(retaining: identity)
    let probe = NativeDVRMemoryProbe(handle: value)
    reservation.setResidentProbe { probe.usedBytes }
  }
  func reserve(_ bytes: Int, operation: DVROperation, stage: DVRFailureStage) throws
    -> NativeDVRBytes
  {
    try NativeDVRBytes(scope: self, bytes: bytes, operation: operation, stage: stage)
  }
  func snapshot(lifecycle: DVRLifecycle) throws -> DVRSnapshot {
    var value: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    let result = kirino_dvr_snapshot(handle, &value, &detail)
    try checkDVRResult(result, operation: .snapshot, stage: .snapshot, detail: detail)
    guard let value else {
      throw DVRFailure.precondition(.unavailable, operation: .snapshot, stage: .snapshot)
    }
    let owner = NativeDVRSnapshot(handle: value, scope: self)
    return try copySnapshot(owner, lifecycle: lifecycle, operation: .snapshot)
  }
  func copySnapshot(_ owner: NativeDVRSnapshot, lifecycle: DVRLifecycle, operation: DVROperation)
    throws -> DVRSnapshot
  {
    let view = kirino_dvr_snapshot_view(owner.handle)!.pointee
    owner.copyReservation = try reserve(
      view.range_count * MemoryLayout<DVRRange>.stride, operation: operation, stage: .snapshotCopy)
    let ranges = UnsafeBufferPointer(start: view.ranges, count: view.range_count).map(DVRRange.init)
    let window: DVRWindowState =
      view.window.state == KIRINO_DVR_ROLLING
      ? .rolling : view.window.state == KIRINO_DVR_ACTIVE ? .active : .sealed
    return DVRSnapshot(
      owner: owner, availability: view.history_enabled ? .enabled : .disabled,
      lifecycle: lifecycle, window: window,
      reason: view.history_enabled ? DVRReason(view.reason) : .disabled, ranges: ranges,
      rangesComplete: true,
      retainedBegin: view.retained_begin, retainedEnd: view.retained_end,
      usedBytes: view.used_bytes, reservedBytes: view.reserved_bytes, peakBytes: view.peak_bytes)
  }
  func statusValue() -> KirinoDVRStatus {
    var value = KirinoDVRStatus()
    _ = kirino_dvr_status(handle, &value)
    return value
  }
  deinit { kirino_dvr_release(handle) }
}
final class NativeDVRBytes: @unchecked Sendable {
  let scope: NativeDVRScope
  private let handle: OpaquePointer
  init(scope: NativeDVRScope, bytes: Int, operation: DVROperation, stage: DVRFailureStage) throws {
    var value: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    let result = kirino_dvr_reserve_bytes(scope.handle, bytes, &value, &detail)
    try checkDVRResult(result, operation: operation, stage: stage, detail: detail)
    guard let value else {
      throw DVRFailure.precondition(.unavailable, operation: operation, stage: stage)
    }
    self.scope = scope
    handle = value
  }
  deinit { kirino_dvr_bytes_release(handle) }
}
final class NativeDVRSnapshot: @unchecked Sendable {
  let handle: OpaquePointer
  let scope: NativeDVRScope
  var copyReservation: NativeDVRBytes?
  init(handle: OpaquePointer, scope: NativeDVRScope) {
    self.handle = handle
    self.scope = scope
  }
  deinit { kirino_dvr_snapshot_release(handle) }
}
final class NativeWriteJob: @unchecked Sendable {
  let handle: OpaquePointer
  let scope: NativeDVRScope
  init(handle: OpaquePointer, scope: NativeDVRScope) {
    self.handle = handle
    self.scope = scope
  }
  deinit { kirino_ts_write_job_release(handle) }
}
final class NativeWriteResult: @unchecked Sendable {
  let handle: OpaquePointer
  let scope: NativeDVRScope
  init(handle: OpaquePointer, scope: NativeDVRScope) {
    self.handle = handle
    self.scope = scope
  }
  deinit { kirino_ts_write_result_release(handle) }
}

private final class NativeDVRMemoryProbe: @unchecked Sendable {
  let handle: OpaquePointer
  init(handle: OpaquePointer) {
    self.handle = handle
    kirino_dvr_retain(handle)
  }
  var usedBytes: Int {
    var usage = KirinoDVRMemoryUsage()
    _ = kirino_dvr_memory_usage(handle, &usage)
    return Int(usage.used_bytes)
  }
  deinit { kirino_dvr_release(handle) }
}
