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
  private var receiverGeneration: UInt64 = 0
  private var lastReceiveEnd: DVRReceiveEnd?
  private var explicitlyFinished = false
  private var receptionRecoveryRequired = false
  private var receptionOperation: UUID?
  private struct CaptureRetirement {
    let id: UUID
    let task: Task<Void, Never>
  }
  private var captureRetirement: CaptureRetirement?
  private var recordAdmissions = 0
  private var rawInputTerminal = false

  public func status() -> DVRStatus {
    DVRStatus(
      native: native?.statusValue(), lifecycle: lifecycle, captureActive: captureActive,
      lastReceiveEnd: lastReceiveEnd, requiresRecovery: receptionRecoveryRequired,
      explicitlyFinished: explicitlyFinished, inputRecreationRequired: rawInputTerminal)
  }
  private func nativeCall(
    _ operation: DVROperation, _ stage: DVRFailureStage,
    _ body: (UnsafeMutablePointer<KirinoDVRFailureDetail>) -> KirinoStatus
  ) throws {
    var detail = KirinoDVRFailureDetail()
    let result = body(&detail)
    try checkDVRResult(
      result, operation: operation, stage: stage, detail: detail, snapshot: status())
  }
  private func failure(_ error: Error, operation: DVROperation, stage: DVRFailureStage)
    -> DVRFailure
  {
    if let failure = error as? DVRFailure {
      let same = failure.context.operation == operation
      return failure.with(status: status(), operation: operation, stage: same ? nil : stage)
    }
    if error is CancellationError {
      return .cancelled(operation: operation, stage: stage, status: status())
    }
    let input = (error as? InputFailure) ?? .ioError
    return .init(
      context: .init(
        operation: operation, stage: stage, cause: .input(.init(input)), status: status()))
  }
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
    guard case .idle = lifecycle else {
      throw DVRFailure.precondition(
        .notIdle, operation: .start, stage: .configuration, status: status())
    }
    self.input = input
    lifecycle = .starting
    do { try await input.registerDVR(self) } catch {
      lifecycle = .failed
      throw failure(error, operation: .start, stage: .bindSource)
    }
    guard case .starting = lifecycle, !Task.isCancelled else {
      await input.unregisterDVR(self)
      throw DVRFailure.cancelled(operation: .start, stage: .captureAttach, status: status())
    }
    guard configuration.buffers.pastBufferBytes > 0 else {
      lifecycle = .receiving
      return
    }
    var stage = DVRFailureStage.nativeCreate
    do {
      let scope = try NativeDVRScope(configuration: configuration, input: input)
      native = scope
      stage = .captureAttach
      let lease = try await acquireCapture(input)
      guard case .starting = lifecycle, !Task.isCancelled else {
        await input.detach(lease)
        throw DVRFailure.cancelled(operation: .start, stage: .captureAttach, status: status())
      }
      pendingCapture = nil
      stage = .bindSource
      try bind(scope, lease: lease, operation: .start, stage: .bindSource)
      launch(scope, lease: lease)
      lifecycle = .receiving
    } catch {
      await input.unregisterDVR(self)
      if case .starting = lifecycle { lifecycle = .failed }
      throw failure(error, operation: .start, stage: stage)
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
  private func bind(
    _ scope: NativeDVRScope, lease: LiveInputLease,
    operation: DVROperation, stage: DVRFailureStage
  ) throws {
    try nativeCall(operation, stage) {
      kirino_dvr_bind_source(
        scope.handle, KirinoSourceID(value: lease.sourceID.value),
        lease.receptionID, lease.connectionRevision, $0)
    }
  }
  private func launch(_ scope: NativeDVRScope, lease: LiveInputLease) {
    receiverGeneration += 1
    captureActive = true
    receptionRecoveryRequired = false
    rawInputTerminal = false
    reception = DVRReceptionScope(
      receptionID: lease.receptionID, connectionRevision: lease.connectionRevision)
    receiver = DVRReceiver(
      scope: scope, lease: lease, generation: receiverGeneration,
      sealed: { [weak self] end in await self?.historySealed(end) ?? false },
      ended: { [weak self] end in await self?.receiveEnded(end) })
  }
  private func historySealed(_ end: DVRReceiveEnd) -> Bool {
    guard end.receiverGeneration == receiverGeneration, end.scopeID == native?.statusValue().dvr_id
    else { return false }
    if !jobs.values.contains(where: { $0.recording }) {
      captureActive = false
      lastReceiveEnd = end
      return false
    }
    return true
  }
  func receiveEnded(_ end: DVRReceiveEnd) {
    guard end.receiverGeneration == receiverGeneration, end.scopeID == native?.statusValue().dvr_id
    else { return }
    captureActive = false
    lastReceiveEnd = end
    if lifecycle == .finishing || lifecycle == .cancelling || lifecycle == .cancelled { return }
    let failed: Bool
    switch end.cause {
    case .inputEnded:
      rawInputTerminal = true
      failed = false
    case .inputFailure(_, let resource):
      rawInputTerminal = resource == nil
      failed = true
    case .nativeFeed, .cancelled: failed = true
    case .windowSealed: return
    }
    if let native {
      _ = kirino_dvr_finish(
        native.handle, failed ? KIRINO_DVR_INPUT_FAILED : KIRINO_DVR_INPUT_ENDED, nil)
    }
    lifecycle = failed ? .failed : .finished
  }
  deinit {
    pendingCapture?.cancel()
    receiver?.cancel()
    if let native { kirino_dvr_cancel(native.handle) }
  }
  public func snapshot() throws -> DVRSnapshot {
    if let native {
      do { return try native.snapshot(lifecycle: lifecycle) } catch {
        throw failure(error, operation: .snapshot, stage: .snapshot)
      }
    }
    return DVRSnapshot(
      owner: nil, availability: .disabled, lifecycle: lifecycle, window: .rolling,
      reason: .disabled, ranges: [], rangesComplete: true, retainedBegin: 0, retainedEnd: 0,
      usedBytes: 0, reservedBytes: 0, peakBytes: 0)
  }
  public func finish() async throws -> DVRSnapshot {
    if case .idle = lifecycle {
      throw DVRFailure.precondition(
        .notReceiving, operation: .finish, stage: .finish, status: status())
    }
    if let native { _ = kirino_dvr_entry_suspend(native.handle) }
    receptionOperation = nil
    receiverGeneration += 1
    explicitlyFinished = true
    lifecycle = .finishing
    await input?.unregisterDVR(self)
    await stopPendingCapture()
    await captureRetirement?.task.value
    if let receiver, let input {
      await input.detach(receiver.lease, drain: true)
      await receiver.join()
    }
    captureActive = false
    receiver = nil
    let active = Array(jobs.values)
    for job in active where job.recording { try await job.finish() }
    if let native { _ = kirino_dvr_finish(native.handle, KIRINO_DVR_INPUT_ENDED, nil) }
    for job in active { _ = await job.result() }
    lifecycle = .finished
    return try snapshot()
  }
  public func cancel() async -> DVRCancellationResult {
    receptionOperation = nil
    if let native { _ = kirino_dvr_entry_suspend(native.handle) }
    receiverGeneration += 1
    lifecycle = .cancelling
    await input?.unregisterDVR(self)
    await stopPendingCapture()
    if let native { kirino_dvr_cancel(native.handle) }
    receiver?.cancel()
    await captureRetirement?.task.value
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
    guard let native, url.isFileURL else {
      throw DVRFailure.precondition(
        url.isFileURL ? .unavailable : .invalidDestination, operation: .export,
        stage: .exportCreate, status: status())
    }
    var request = range.native
    var opts = KirinoTSWriteOptions(synchronize_to_storage: options.synchronizeToStorage)
    var handle: OpaquePointer?
    try nativeCall(.export, .exportCreate) { detail in
      url.path.withCString { path in
        kirino_dvr_export_create(native.handle, &request, path, &opts, &handle, detail)
      }
    }
    return register(handle!, scope: native, recording: false)
  }
  public func record(
    from start: DVRRecordingStart, to url: URL,
    options: TSWriteOptions = .init()
  ) async throws -> TSWriteJob {
    guard lifecycle == .receiving else {
      throw DVRFailure.precondition(
        .notReceiving, operation: .record, stage: .recordPrecondition, status: status())
    }
    guard let input else {
      throw DVRFailure.precondition(
        .missingInput, operation: .record, stage: .recordPrecondition, status: status())
    }
    guard url.isFileURL else {
      throw DVRFailure.precondition(
        .invalidDestination, operation: .record, stage: .recordPrecondition, status: status())
    }
    guard receptionOperation == nil else {
      throw DVRFailure.precondition(
        .operationInProgress, operation: .record, stage: .recordPrecondition, status: status())
    }
    guard !receptionRecoveryRequired, native?.statusValue().finished != true else {
      throw DVRFailure.precondition(
        .recoveryRequired, operation: .record, stage: .recordPrecondition, status: status())
    }
    recordAdmissions += 1
    defer { recordAdmissions -= 1 }
    var lease: LiveInputLease?
    if !captureActive {
      await captureRetirement?.task.value
      let retired = receiver
      await retired?.join()
      guard lifecycle == .receiving, !Task.isCancelled else {
        throw DVRFailure.cancelled(operation: .record, stage: .recordAttach, status: status())
      }
      if receiver === retired { receiver = nil }
      if !captureActive {
        if configuration.buffers.pastBufferBytes == 0, native == nil {
          do { native = try NativeDVRScope(configuration: configuration, input: input) } catch {
            throw failure(error, operation: .record, stage: .nativeCreate)
          }
        }
        let candidate: LiveInputLease
        do { candidate = try await acquireCapture(input) } catch {
          throw failure(error, operation: .record, stage: .recordAttach)
        }
        guard lifecycle == .receiving, !Task.isCancelled else {
          await input.detach(candidate)
          throw DVRFailure.cancelled(operation: .record, stage: .recordAttach, status: status())
        }
        if !captureActive { lease = candidate }
        pendingCapture = nil
      }
    }
    guard let native else {
      throw DVRFailure.precondition(
        .unavailable, operation: .record, stage: .recordCreate, status: status())
    }
    do {
      if let lease {
        let binding = native.statusValue()
        if binding.raw_source.value != 0
          && (binding.raw_source.value != lease.sourceID.value
            || binding.reception_id != lease.receptionID
            || binding.connection_revision != lease.connectionRevision)
        {
          receptionRecoveryRequired = true
          throw DVRFailure.precondition(
            .recoveryRequired, operation: .record, stage: .recordBind, status: status())
        }
        if binding.raw_source.value == 0 {
          try bind(native, lease: lease, operation: .record, stage: .recordBind)
        } else {
          try nativeCall(.record, .recordBind) {
            kirino_dvr_resume_capture(
              native.handle, KirinoSourceID(value: lease.sourceID.value),
              lease.receptionID, lease.connectionRevision, $0)
          }
        }
      }
      var request = KirinoDVRRecordingStart()
      switch start {
      case .liveEdge: request.kind = KIRINO_DVR_RECORD_LIVE_EDGE
      case .position(let position):
        request.kind = KIRINO_DVR_RECORD_POSITION
        request.position = position.native
      }
      var opts = KirinoTSWriteOptions(synchronize_to_storage: options.synchronizeToStorage)
      var handle: OpaquePointer?
      try nativeCall(.record, .recordCreate) { detail in
        url.path.withCString { path in
          kirino_dvr_record_create(native.handle, &request, path, &opts, &handle, detail)
        }
      }
      let job = register(handle!, scope: native, recording: true)
      if let lease { launch(native, lease: lease) }
      return job
    } catch {
      if let lease { await input.detach(lease) }
      throw failure(error, operation: .record, stage: .recordCreate)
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
  #if DEBUG
    private var captureRetirementCheckpoint: (@Sendable () async -> Void)?
    func observeCaptureRetirement(_ checkpoint: (@Sendable () async -> Void)?) {
      captureRetirementCheckpoint = checkpoint
    }
  #endif
  private func retireCapture() -> CaptureRetirement? {
    guard let retired = receiver else {
      captureActive = false
      return captureRetirement
    }
    let previous = captureRetirement
    receiverGeneration += 1
    receiver = nil
    captureActive = false
    retired.cancel()
    let retirement = CaptureRetirement(
      id: UUID(),
      task: Task {
        await previous?.task.value
        await retired.join()
      })
    captureRetirement = retirement
    return retirement
  }
  private func completeRetirement(_ retirement: CaptureRetirement?) {
    if let retirement, captureRetirement?.id == retirement.id { captureRetirement = nil }
  }
  private func jobEnded(_ id: UUID) async {
    jobs.removeValue(forKey: id)
    guard !jobs.values.contains(where: { $0.recording }) else { return }
    var window = KirinoDVRWindowResult()
    if let native { _ = kirino_dvr_window(native.handle, &window) }
    if configuration.buffers.pastBufferBytes == 0 || window.state == KIRINO_DVR_SEALED {
      let retirement = retireCapture()
      #if DEBUG
        if let captureRetirementCheckpoint { await captureRetirementCheckpoint() }
      #endif
      await retirement?.task.value
      completeRetirement(retirement)
    }
  }
  func playbackSource(at position: DVRPosition) throws -> DVRPlaybackSource {
    guard let native, let input, let reception else {
      throw DVRFailure.precondition(
        .unavailable, operation: .reader, stage: .readerCreate, status: status())
    }
    var request = position.native
    var result = KirinoDVRReaderResult()
    try nativeCall(.reader, .readerCreate) {
      kirino_dvr_reader_create(native.handle, &request, &result, $0)
    }
    guard let reader = result.reader else {
      throw DVRFailure.rejected(
        DVRReason(result.reason), operation: .reader, stage: .readerCreate, status: status())
    }
    return DVRPlaybackSource(
      owner: self, input: input, scope: native,
      reader: NativeDVRReader(handle: reader, scope: native), requested: position,
      accessPoint: DVRPosition(result.access_point), clock: DVRClockBinding(result.clock),
      reception: reception)
  }
  public func resolvePresentedPosition(_ proof: DVRPresentedSourcePosition) throws -> DVRPosition {
    guard let native else {
      throw DVRFailure.precondition(
        .unavailable, operation: .resolve, stage: .resolve, status: status())
    }
    var request = proof.native
    var result = KirinoDVRPositionResult()
    try nativeCall(.resolve, .resolve) {
      kirino_dvr_resolve_source_position(native.handle, &request, &result, $0)
    }
    guard result.reason == KIRINO_DVR_AVAILABLE else {
      throw DVRFailure.rejected(
        DVRReason(result.reason), operation: .resolve, stage: .resolve, status: status())
    }
    return DVRPosition(result.position)
  }
  public func restartReception() async throws -> DVRReceptionRestartResult {
    guard !explicitlyFinished, lifecycle != .cancelled, lifecycle != .cancelling,
      lifecycle != .finishing
    else {
      throw DVRFailure.precondition(
        .terminalState, operation: .restart, stage: .restart, status: status())
    }
    guard receptionOperation == nil, recordAdmissions == 0, lifecycle != .starting,
      lifecycle != .idle
    else {
      throw DVRFailure.precondition(
        .operationInProgress, operation: .restart, stage: .restart, status: status())
    }
    guard !jobs.values.contains(where: { $0.recording }) else {
      throw DVRFailure.precondition(
        .recordingsDraining, operation: .restart, stage: .restart, status: status())
    }
    guard status().readerCount == 0 else {
      throw DVRFailure.precondition(
        .historyInUse, operation: .restart, stage: .restart, status: status())
    }
    guard let input else {
      throw DVRFailure.precondition(
        .missingInput, operation: .restart, stage: .restart, status: status())
    }
    if lifecycle == .receiving, captureActive, !receptionRecoveryRequired,
      status().window != .sealed, !status().inputFinished
    {
      return .alreadyReceiving(status())
    }
    let operation = UUID()
    let previousID = status().dvrID
    receptionOperation = operation
    if let native { _ = kirino_dvr_entry_suspend(native.handle) }
    receiverGeneration += 1
    let retired = receiver
    receiver = nil
    captureActive = false
    lifecycle = .starting
    var candidate: LiveInputLease?
    var stage = DVRFailureStage.restart
    do {
      retired?.cancel()
      await captureRetirement?.task.value
      await retired?.join()
      try checkReceptionOperation(operation)
      try await input.registerDVR(self)
      try checkReceptionOperation(operation)
      let raw = await input.receptionState()
      try checkReceptionOperation(operation)
      let termination: DVRInputTermination?
      switch raw {
      case .ended(let revision): termination = .ended(connectionRevision: revision)
      case .failed(let revision, let reason):
        termination = .failed(connectionRevision: revision, reason: reason)
      case .absent, .receiving: termination = nil
      }
      if let termination {
        rawInputTerminal = true
        throw DVRFailure(
          context: .init(
            operation: .restart, stage: .restart,
            cause: .precondition(.inputRecreationRequired), status: status(),
            inputTermination: termination))
      }
      stage = .captureAttach
      let lease = try await acquireCapture(input)
      candidate = lease
      pendingCapture = nil
      try checkReceptionOperation(operation)
      stage = .nativeCreate
      if native == nil { native = try NativeDVRScope(configuration: configuration, input: input) }
      let scope = native!
      stage = .restart
      try nativeCall(.restart, .restart) {
        kirino_dvr_restart_bound(
          scope.handle,
          KirinoSourceID(value: lease.sourceID.value), lease.receptionID, lease.connectionRevision,
          $0)
      }
      launch(scope, lease: lease)
      lifecycle = .receiving
      receptionOperation = nil
      return .restarted(previousDVRID: previousID, status: status())
    } catch {
      if let candidate { await input.detach(candidate) }
      if receptionOperation == operation {
        receptionOperation = nil
        lifecycle = .failed
        receptionRecoveryRequired = true
      }
      throw failure(error, operation: .restart, stage: stage)
    }
  }
  private func checkReceptionOperation(_ operation: UUID) throws {
    guard receptionOperation == operation, lifecycle == .starting, !Task.isCancelled else {
      throw DVRFailure.cancelled(operation: .restart, stage: .restart, status: status())
    }
  }
  func prepareEntry(at position: DVRPosition, retaining previous: PreparedSource? = nil) throws
    -> PreparedDVREntry
  {
    guard lifecycle == .receiving, let native, let input, let reception else {
      throw DVRFailure.precondition(
        .notReceiving, operation: .entry, stage: .entryPrepare, status: status())
    }
    do {
      return try PreparedDVREntry(
        owner: self, input: input, scope: native, position: position,
        reception: reception, receiverGeneration: receiverGeneration, status: status(),
        retaining: previous)
    } catch { throw failure(error, operation: .entry, stage: .entryPrepare) }
  }
  func completeEntry(_ receipt: DVREntryReceipt) async {
    guard receipt.historyGeneration == native?.statusValue().dvr_id,
      receipt.receiverGeneration == receiverGeneration, receipt.sealed,
      !jobs.values.contains(where: { $0.recording })
    else { return }
    let retirement = retireCapture()
    await retirement?.task.value
    completeRetirement(retirement)
  }
  func resumeRollingPreservingDelay(
    expectedScope: NativeDVRScope, expectedDVRID: UInt64,
    expectedReception: DVRReceptionScope, gate: DVRReturnCommitGate
  ) throws {
    try gate.commit {
      let current = status()
      guard let native, native === expectedScope, current.dvrID == expectedDVRID,
        let reception, reception.receptionID == expectedReception.receptionID,
        reception.connectionRevision == expectedReception.connectionRevision
      else {
        throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive, status: current)
      }
      if current.window == .sealed {
        throw DVRFailure.rejected(
          current.reason, operation: .returnToLive, stage: .returnToLive, status: current)
      }
      guard lifecycle == .receiving, captureActive, !current.inputFinished else {
        throw DVRFailure.precondition(
          .notReceiving, operation: .returnToLive, stage: .returnToLive, status: current)
      }
      guard !receptionRecoveryRequired, receptionOperation == nil else {
        throw DVRFailure.precondition(
          .recoveryRequired, operation: .returnToLive, stage: .returnToLive, status: current)
      }
      guard current.window == .active else {
        throw DVRFailure.precondition(
          .unavailable, operation: .returnToLive, stage: .returnToLive, status: current)
      }
      try nativeCall(.returnToLive, .returnToLive) { kirino_dvr_resume_rolling(native.handle, $0) }
    }
  }
  func prepareLiveReturn() async throws {
    guard let native, let input else {
      throw DVRFailure.precondition(
        .unavailable, operation: .returnToLive, stage: .returnToLive, status: status())
    }
    if case .starting = lifecycle {
      throw DVRFailure.precondition(
        .operationInProgress, operation: .returnToLive, stage: .returnToLive, status: status())
    }
    if case .cancelling = lifecycle {
      throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive, status: status())
    }
    if case .cancelled = lifecycle {
      throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive, status: status())
    }
    _ = kirino_dvr_entry_suspend(native.handle)
    var window = KirinoDVRWindowResult()
    try checkDVRResult(
      kirino_dvr_window(native.handle, &window), operation: .returnToLive, stage: .returnToLive,
      snapshot: status())
    if window.state != KIRINO_DVR_SEALED && captureActive {
      let status = kirino_dvr_resume_rolling(native.handle, nil)
      if status == KIRINO_OK { return }
      if status != KIRINO_END {
        try checkDVRResult(
          status, operation: .returnToLive, stage: .returnToLive, snapshot: self.status())
      }
    }
    lifecycle = .starting
    do {
      let preserve = captureActive && jobs.values.contains(where: { $0.recording })
      if !preserve {
        receiverGeneration += 1
        await captureRetirement?.task.value
        receiver?.cancel()
        await receiver?.join()
        guard case .starting = lifecycle else {
          throw DVRFailure.cancelled(
            operation: .returnToLive, stage: .returnToLive, status: status())
        }
        receiver = nil
        captureActive = false
      }
      try nativeCall(.returnToLive, .clear) { kirino_dvr_clear(native.handle, preserve, $0) }
      if !captureActive {
        let lease = try await acquireCapture(input)
        pendingCapture = nil
        guard case .starting = lifecycle, !Task.isCancelled else {
          await input.detach(lease)
          throw DVRFailure.cancelled(
            operation: .returnToLive, stage: .returnToLive, status: status())
        }
        do {
          try bind(native, lease: lease, operation: .returnToLive, stage: .bindSource)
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
