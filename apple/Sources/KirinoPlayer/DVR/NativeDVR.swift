// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeDVRScope: @unchecked Sendable {
  let handle: OpaquePointer
  let identity: SourceIdentity
  private let reservation: LiveInputReservation
  init(configuration: DVRConfiguration, input: LiveInputSession) throws {
    reservation = try input.budget.reserve(
      configuration.resourceLimits.maxTotalBytes, resident: false)
    var limits = try configuration.native
    var value: OpaquePointer?
    try checkDVR(kirino_dvr_create(nil, &limits, &value))
    guard let value, let identity = kirino_dvr_identity(value) else { throw DVRFailure.limit }
    handle = value
    self.identity = SourceIdentity(retaining: identity)
    let probe = NativeDVRMemoryProbe(handle: value)
    reservation.setResidentProbe { probe.usedBytes }
  }
  func reserve(_ bytes: Int) throws -> NativeDVRBytes {
    try NativeDVRBytes(scope: self, bytes: bytes)
  }
  func snapshot(lifecycle: DVRLifecycle) throws -> DVRSnapshot {
    var value: OpaquePointer?
    try checkDVR(kirino_dvr_snapshot(handle, &value))
    guard let value else { throw DVRFailure.limit }
    let owner = NativeDVRSnapshot(handle: value, scope: self)
    let view = kirino_dvr_snapshot_view(value)!.pointee
    owner.copyReservation = try reserve(view.range_count * MemoryLayout<DVRRange>.stride)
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
  deinit { kirino_dvr_release(handle) }
}
final class NativeDVRBytes: @unchecked Sendable {
  let scope: NativeDVRScope
  private let handle: OpaquePointer
  init(scope: NativeDVRScope, bytes: Int) throws {
    var value: OpaquePointer?
    try checkDVR(kirino_dvr_reserve_bytes(scope.handle, bytes, &value))
    guard let value else { throw DVRFailure.limit }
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
