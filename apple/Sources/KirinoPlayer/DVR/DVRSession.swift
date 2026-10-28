// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public actor DVRSession {
  #if DEBUG
    nonisolated let diagnosticMailbox = DiagnosticMailbox<InputDiagnosticSnapshot?>(nil)
    private func publishDiagnosticState() {
      var value = InputDiagnosticSnapshot(observedAt: diagnosticUptime(), sourceKind: "dvr")
      value.dvrLifecycle = String(describing: lifecycle)
      value.captureActive = captureActive
      value.receptionRevision = reception?.connectionRevision
      diagnosticMailbox.publish(value)
    }
  #endif
  let configuration: DVRConfiguration
  var native: NativeDVRScope?
  private var input: LiveInputSession?
  private var receiver: DVRReceiver?
  private var pendingCapture: Task<LiveInputLease, Error>?
  private var pendingCaptureID: UUID?
  private var captureActive = false {
    didSet {
      #if DEBUG
        publishDiagnosticState()
      #endif
    }
  }
  private var reception: DVRReceptionScope? {
    didSet {
      #if DEBUG
        publishDiagnosticState()
      #endif
    }
  }
  private var lifecycle = DVRLifecycle.idle {
    didSet {
      #if DEBUG
        publishDiagnosticState()
      #endif
    }
  }
  private var jobs: [UUID: TSWriteJob] = [:]
  public init(configuration: DVRConfiguration) throws {
    _ = try configuration.native
    self.configuration = configuration
  }
  public func start(_ input: LiveInputSession) async throws {
    try await withTaskCancellationHandler {
      try await startReceiving(input)
    } onCancel: {
      Task { _ = await self.cancel() }
    }
  }
  private func startReceiving(_ input: LiveInputSession) async throws {
    guard case .idle = lifecycle else { throw DVRFailure.invalidOperation }
    self.input = input
    lifecycle = .starting
    do { try await input.registerDVR(self) } catch {
      lifecycle = .failed
      throw error
    }
    guard case .starting = lifecycle, !Task.isCancelled else {
      await input.unregisterDVR(self)
      throw DVRFailure.cancelled
    }
    guard configuration.buffers.pastBufferBytes > 0 else {
      lifecycle = .receiving
      return
    }
    do {
      let scope = try NativeDVRScope(configuration: configuration, input: input)
      native = scope
      let lease = try await acquireCapture(input)
      guard case .starting = lifecycle, !Task.isCancelled else {
        await input.detach(lease)
        throw DVRFailure.cancelled
      }
      pendingCapture = nil
      try bind(scope, lease: lease)
      launch(scope, lease: lease)
      lifecycle = .receiving
    } catch {
      await input.unregisterDVR(self)
      if case .starting = lifecycle { lifecycle = .failed }
      throw error
    }
  }
  private func acquireCapture(_ input: LiveInputSession) async throws -> LiveInputLease {
    if pendingCapture == nil {
      pendingCaptureID = UUID()
      pendingCapture = Task { try await input.attach(.captureFeed) }
    }
    let id = pendingCaptureID
    let task = pendingCapture!
    do {
      return try await withTaskCancellationHandler {
        try await task.value
      } onCancel: {
        Task { await self.cancelStartingCapture(id) }
      }
    } catch {
      if pendingCaptureID == id {
        pendingCapture = nil
        pendingCaptureID = nil
      }
      throw error
    }
  }
  private func cancelStartingCapture(_ id: UUID?) {
    guard pendingCaptureID == id, case .starting = lifecycle else { return }
    pendingCapture?.cancel()
  }
  private func stopPendingCapture() async {
    let pending = pendingCapture
    pending?.cancel()
    if let lease = try? await pending?.value {
      lease.driver.cancel()
      await lease.driver.join()
    }
    pendingCapture = nil
  }
  private func bind(_ scope: NativeDVRScope, lease: LiveInputLease) throws {
    try checkDVR(
      kirino_dvr_bind_source(
        scope.handle, KirinoSourceID(value: lease.sourceID.value),
        lease.receptionID, lease.connectionRevision))
  }
  private func launch(_ scope: NativeDVRScope, lease: LiveInputLease) {
    captureActive = true
    reception = DVRReceptionScope(
      receptionID: lease.receptionID, connectionRevision: lease.connectionRevision)
    receiver = DVRReceiver(
      scope: scope, lease: lease,
      sealed: { [weak self] in await self?.historySealed() ?? false },
      ended: { [weak self] failed in await self?.receiveEnded(failed) })
  }
  private func historySealed() -> Bool {
    if !jobs.values.contains(where: { $0.recording }) {
      captureActive = false
      return false
    }
    return true
  }
  private func receiveEnded(_ failed: Bool) {
    captureActive = false
    if case .finishing = lifecycle { return }
    if case .cancelling = lifecycle { return }
    if case .cancelled = lifecycle { return }
    if let native {
      _ = kirino_dvr_finish(
        native.handle, failed ? KIRINO_DVR_INPUT_FAILED : KIRINO_DVR_INPUT_ENDED)
    }
    lifecycle = failed ? .failed : .finished
  }
  deinit {
    pendingCapture?.cancel()
    receiver?.cancel()
    if let native { kirino_dvr_cancel(native.handle) }
  }
  public func snapshot() throws -> DVRSnapshot {
    if let native { return try native.snapshot(lifecycle: lifecycle) }
    return DVRSnapshot(
      owner: nil, availability: .disabled, lifecycle: lifecycle, window: .rolling,
      reason: .disabled, ranges: [], rangesComplete: true, retainedBegin: 0, retainedEnd: 0,
      usedBytes: 0, reservedBytes: 0, peakBytes: 0)
  }
  public func finish() async throws -> DVRSnapshot {
    if case .idle = lifecycle { throw DVRFailure.invalidOperation }
    lifecycle = .finishing
    await input?.unregisterDVR(self)
    await stopPendingCapture()
    if let receiver, let input {
      await input.detach(receiver.lease, drain: true)
      await receiver.join()
    }
    captureActive = false
    receiver = nil
    let active = Array(jobs.values)
    for job in active where job.recording { try await job.finish() }
    if let native { _ = kirino_dvr_finish(native.handle, KIRINO_DVR_INPUT_ENDED) }
    for job in active { _ = await job.result() }
    lifecycle = .finished
    return try snapshot()
  }
  public func cancel() async -> DVRCancellationResult {
    lifecycle = .cancelling
    await input?.unregisterDVR(self)
    await stopPendingCapture()
    if let native { kirino_dvr_cancel(native.handle) }
    receiver?.cancel()
    await receiver?.join()
    receiver = nil
    captureActive = false
    let active = Array(jobs.values)
    for job in active { await job.cancel() }
    var results: [TSWriteResult] = []
    for job in active { results.append(await job.result()) }
    lifecycle = .cancelled
    let final: DVRSnapshot
    do { final = try snapshot() } catch {
      var memory = KirinoDVRMemoryUsage()
      var window = KirinoDVRWindowResult()
      if let native {
        _ = kirino_dvr_memory_usage(native.handle, &memory)
        _ = kirino_dvr_window(native.handle, &window)
      }
      final = DVRSnapshot(
        owner: nil,
        availability: configuration.buffers.pastBufferBytes == 0 ? .disabled : .enabled,
        lifecycle: .cancelled,
        window: window.state == KIRINO_DVR_SEALED
          ? .sealed : window.state == KIRINO_DVR_ACTIVE ? .active : .rolling,
        reason: DVRReason(KIRINO_DVR_LIMIT), ranges: [], rangesComplete: false,
        retainedBegin: window.begin_offset, retainedEnd: window.accepted_end,
        usedBytes: memory.used_bytes, reservedBytes: memory.reserved_bytes,
        peakBytes: memory.peak_bytes)
    }
    return DVRCancellationResult(snapshot: final, jobs: results)
  }
  public func export(_ range: DVRRange, to url: URL, options: TSWriteOptions = .init()) throws
    -> TSWriteJob
  {
    guard let native, url.isFileURL else { throw DVRFailure.invalidOperation }
    var request = range.native
    var opts = KirinoTSWriteOptions(synchronize_to_storage: options.synchronizeToStorage)
    var handle: OpaquePointer?
    try url.path.withCString {
      try checkDVR(kirino_dvr_export_create(native.handle, &request, $0, &opts, &handle))
    }
    return register(handle!, scope: native, recording: false)
  }
  public func record(
    from start: DVRRecordingStart, to url: URL,
    options: TSWriteOptions = .init()
  ) async throws -> TSWriteJob {
    guard case .receiving = lifecycle, let input, url.isFileURL else {
      throw DVRFailure.invalidOperation
    }
    var lease: LiveInputLease?
    if !captureActive {
      await receiver?.join()
      receiver = nil
      if configuration.buffers.pastBufferBytes == 0, native == nil {
        native = try NativeDVRScope(configuration: configuration, input: input)
      }
      let candidate = try await acquireCapture(input)
      guard case .receiving = lifecycle, !Task.isCancelled else {
        await input.detach(candidate)
        throw DVRFailure.cancelled
      }
      if !captureActive { lease = candidate }
      pendingCapture = nil
    }
    guard let native else { throw DVRFailure.unavailable }
    do {
      if let lease { try bind(native, lease: lease) }
      var request = KirinoDVRRecordingStart()
      switch start {
      case .liveEdge: request.kind = KIRINO_DVR_RECORD_LIVE_EDGE
      case .position(let position):
        request.kind = KIRINO_DVR_RECORD_POSITION
        request.position = position.native
      }
      var opts = KirinoTSWriteOptions(synchronize_to_storage: options.synchronizeToStorage)
      var handle: OpaquePointer?
      try url.path.withCString {
        try checkDVR(kirino_dvr_record_create(native.handle, &request, $0, &opts, &handle))
      }
      let job = register(handle!, scope: native, recording: true)
      if let lease { launch(native, lease: lease) }
      return job
    } catch {
      if let lease { await input.detach(lease) }
      throw error
    }
  }
  private func register(_ handle: OpaquePointer, scope: NativeDVRScope, recording: Bool)
    -> TSWriteJob
  {
    let id = UUID()
    let job = TSWriteJob(
      native: NativeWriteJob(handle: handle, scope: scope), recording: recording,
      onCompletion: { [weak self] in await self?.jobEnded(id) })
    jobs[id] = job
    return job
  }
  private func jobEnded(_ id: UUID) async {
    jobs.removeValue(forKey: id)
    guard !jobs.values.contains(where: { $0.recording }) else { return }
    var window = KirinoDVRWindowResult()
    if let native { _ = kirino_dvr_window(native.handle, &window) }
    if configuration.buffers.pastBufferBytes == 0 || window.state == KIRINO_DVR_SEALED {
      receiver?.cancel()
      await receiver?.join()
      receiver = nil
      captureActive = false
      if configuration.buffers.pastBufferBytes == 0 { native = nil }
    }
  }
  func playbackSource(at position: DVRPosition) throws -> DVRPlaybackSource {
    guard let native, let input, let reception else { throw DVRFailure.unavailable }
    var request = position.native
    var result = KirinoDVRReaderResult()
    try checkDVR(kirino_dvr_reader_create(native.handle, &request, &result))
    guard let reader = result.reader else { throw DVRFailure.rejected(DVRReason(result.reason)) }
    return DVRPlaybackSource(
      owner: self, input: input, scope: native,
      reader: NativeDVRReader(handle: reader, scope: native), requested: position,
      accessPoint: DVRPosition(result.access_point), clock: DVRClockBinding(result.clock),
      reception: reception)
  }
  public func resolvePresentedPosition(_ proof: DVRPresentedSourcePosition) throws -> DVRPosition {
    guard let native else { throw DVRFailure.unavailable }
    var request = proof.native
    var result = KirinoDVRPositionResult()
    try checkDVR(kirino_dvr_resolve_source_position(native.handle, &request, &result))
    guard result.reason == KIRINO_DVR_AVAILABLE else {
      throw DVRFailure.rejected(DVRReason(result.reason))
    }
    return DVRPosition(result.position)
  }
  func enter(at position: DVRPosition) async throws -> DVRSnapshot {
    guard let native else { throw DVRFailure.unavailable }
    var request = position.native
    var result = KirinoDVRWindowResult()
    try checkDVR(kirino_dvr_enter(native.handle, &request, &result))
    guard result.reason == KIRINO_DVR_AVAILABLE || result.reason == KIRINO_DVR_FUTURE_LIMIT else {
      throw DVRFailure.rejected(DVRReason(result.reason))
    }
    if result.state == KIRINO_DVR_SEALED && !jobs.values.contains(where: { $0.recording }) {
      captureActive = false
      receiver?.cancel()
      await receiver?.join()
      receiver = nil
    }
    return try snapshot()
  }
  func prepareLiveReturn() async throws {
    guard let native, let input else { throw DVRFailure.unavailable }
    if case .starting = lifecycle { throw DVRFailure.invalidOperation }
    if case .cancelling = lifecycle { throw DVRFailure.cancelled }
    if case .cancelled = lifecycle { throw DVRFailure.cancelled }
    var window = KirinoDVRWindowResult()
    try checkDVR(kirino_dvr_window(native.handle, &window))
    if window.state != KIRINO_DVR_SEALED && captureActive {
      let status = kirino_dvr_resume_rolling(native.handle)
      if status == KIRINO_OK { return }
      if status != KIRINO_END { try checkDVR(status) }
    }
    lifecycle = .starting
    do {
      let preserve = captureActive && jobs.values.contains(where: { $0.recording })
      if !preserve {
        receiver?.cancel()
        await receiver?.join()
        guard case .starting = lifecycle else { throw DVRFailure.cancelled }
        receiver = nil
        captureActive = false
      }
      try checkDVR(kirino_dvr_clear(native.handle, preserve))
      if !captureActive {
        let lease = try await acquireCapture(input)
        pendingCapture = nil
        guard case .starting = lifecycle, !Task.isCancelled else {
          await input.detach(lease)
          throw DVRFailure.cancelled
        }
        do {
          try bind(native, lease: lease)
          launch(native, lease: lease)
        } catch {
          await input.detach(lease)
          throw error
        }
      }
      lifecycle = .receiving
    } catch {
      if case .starting = lifecycle { lifecycle = .failed }
      throw error
    }
  }

}
