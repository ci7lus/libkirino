// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

protocol MediaWorking: AnyObject, Sendable {
  #if DEBUG
    var diagnosticSnapshot: WorkerDiagnosticSnapshot? { get }
  #endif
  var events: WorkerEvents { get }
  var information: InformationMailbox? { get }
  var playbackStatistics: WorkerPlaybackStatistics? { get }
  func start(
    source: PreparedSource, purpose: OpenPurpose, service: PlaybackServiceSelector,
    generation: UInt64,
    seek: RecordingSeekTarget?)
  func cancel()
  func join() async
  func selectAudio(_ command: AudioSelectionCommand)
  func selectVideo(_ command: VideoSelectionCommand)
  func requestInformation()
  func requestInformationRetry()
  func configureBroadcast(_ command: BroadcastCommand)
  func configureMMTApplication(_ observation: MMTApplicationReception?)
  func configureCaptionBudget(_ budget: CaptionBudget?)
  func configureCommercialDetector(_ detector: CommercialDetector?)
  func configureVideoBudget(_ budget: VideoImageBudget?)
}

extension MediaWorking {
  #if DEBUG
    var diagnosticSnapshot: WorkerDiagnosticSnapshot? { nil }
  #endif
  var information: InformationMailbox? { nil }
  var playbackStatistics: WorkerPlaybackStatistics? { nil }
  func requestInformation() {}
  func requestInformationRetry() { requestInformation() }
  func configureBroadcast(_ command: BroadcastCommand) {}
  func configureMMTApplication(_ observation: MMTApplicationReception?) {
    observation?.finish(.unsupported)
  }
  func configureCommercialDetector(_ detector: CommercialDetector?) {}
}

extension PlaybackFailure {
  var diagnostic: PlaybackDiagnostic {
    let code: KirinoStatus
    switch self {
    case .cancelled: code = KIRINO_CANCELLED
    case .unsupported, .unavailableService: code = KIRINO_UNSUPPORTED
    case .limit: code = KIRINO_LIMIT
    case .invalidState, .invalidValue: code = KIRINO_INVALID_DATA
    case .sourceChanged: code = KIRINO_SOURCE_CHANGED
    case .dvr(let value):
      let raw: Int32
      if case .native(let status, _) = value.context.cause, status != Int32(KIRINO_OK.rawValue) {
        raw = status
      } else {
        switch value.kind {
        case .limit: raw = Int32(KIRINO_LIMIT.rawValue)
        case .noMemory: raw = Int32(KIRINO_NO_MEMORY.rawValue)
        case .cancelled: raw = Int32(KIRINO_CANCELLED.rawValue)
        case .invalidOperation, .invalidConfiguration: raw = Int32(KIRINO_INVALID_DATA.rawValue)
        default: raw = Int32(KIRINO_UNSUPPORTED.rawValue)
        }
      }
      return PlaybackDiagnostic(
        code: raw, recoverable: false, cause: value.kind == .limit ? .unnamedLimit : nil,
        origin: .dvrInput, dvrContext: value.context)
    case .failed(let value):
      return PlaybackDiagnostic(code: value, recoverable: false)
    }
    return PlaybackDiagnostic(
      code: Int32(code.rawValue), recoverable: false,
      cause: code == KIRINO_LIMIT ? .unnamedLimit : nil)
  }
}

final class MediaWorker: MediaWorking, @unchecked Sendable {
  #if DEBUG
    private let diagnosticMailbox = DiagnosticMailbox<WorkerDiagnosticSnapshot?>(nil)
    var diagnosticSnapshot: WorkerDiagnosticSnapshot? { diagnosticMailbox.load() }
  #endif
  let events: WorkerEvents
  let information: InformationMailbox? = InformationMailbox()
  private let lock = NSCondition()
  private let queue = DispatchQueue(label: "org.libkirino.media-worker")
  private var statisticsSnapshot: WorkerPlaybackStatistics?
  var playbackStatistics: WorkerPlaybackStatistics? { lock.withLock { statisticsSnapshot } }
  private let limits: PlaybackLimits
  private let deinterlace: DeinterlaceMode
  private var captionBudget: CaptionBudget?
  private var commercialDetector: CommercialDetector?
  private var videoImageBudget: VideoImageBudget?
  private var input: (any InputDriver)?
  private var task: Task<Void, Never>?
  private struct TimingTimeout: Error {}
  private struct TimingInput {
    let opened: OpenedRawInput
    let deadline: ContinuousClock.Instant
    let analysis: NativeAnalysis
  }
  private var pendingTiming: TimingInput?
  private var activeTiming: (any InputDriver)?
  private var timingOpenFailure: KirinoRecordingTimeReason?
  private var cancelled = false
  private var reachedEnd = false
  var hasReachedEnd: Bool { lock.withLock { reachedEnd } }
  private var audioSelection: AudioSelectionCommand?
  private var videoSelection: VideoSelectionCommand?
  private var informationRequested = false
  private var informationRetry: (id: UUID, work: DispatchWorkItem)?
  private var informationRetryDeadline = InformationRetryDeadline()
  private var broadcastCommand: BroadcastCommand?
  private var mmtApplication: MMTApplicationReception?
  private var mmtApplicationRevision: UInt64 = 0
  init(limits: PlaybackLimits = PlaybackLimits(), deinterlace: DeinterlaceMode = DeinterlaceMode())
  {
    self.limits = limits
    self.deinterlace = deinterlace
    events = WorkerEvents(limits: limits)
  }
  private var isCancelled: Bool { lock.withLock { cancelled } }
  var waitingReaders: Int { (lock.withLock { input } as? HTTPInput)?.waitingReaders ?? 0 }
  func selectAudio(_ command: AudioSelectionCommand) {
    let driver = lock.withLock {
      audioSelection = command
      lock.broadcast()
      return input
    }
    events.wake()
    driver?.interrupt()
  }

  func selectVideo(_ command: VideoSelectionCommand) {
    let driver = lock.withLock {
      videoSelection = command
      lock.broadcast()
      return input
    }
    events.wake()
    driver?.interrupt()
  }

  func configureCaptionBudget(_ budget: CaptionBudget?) {
    lock.withLock { if task == nil { captionBudget = budget } }
  }
  func configureCommercialDetector(_ detector: CommercialDetector?) {
    lock.withLock { if task == nil { commercialDetector = detector } }
  }
  func configureVideoBudget(_ budget: VideoImageBudget?) {
    lock.withLock { if task == nil { videoImageBudget = budget } }
  }
  func requestInformationRetry() {
    let retry: DispatchWorkItem? = lock.withLock {
      guard !cancelled, informationRetryDeadline.request(now: .now) else { return nil }
      let id = UUID()
      let work = makeInformationRetry(id: id)
      informationRetry = (id, work)
      return work
    }
    if let retry { enqueueInformationRetry(retry, delay: InformationRetryDeadline.minimumDelay) }
  }
  private func makeInformationRetry(id: UUID) -> DispatchWorkItem {
    DispatchWorkItem { [weak self] in self?.performInformationRetry(id: id) }
  }
  private func performInformationRetry(id: UUID) {
    var wake = false
    let retry: (DispatchWorkItem, Duration)? = lock.withLock {
      guard !cancelled, informationRetry?.id == id else { return nil }
      switch informationRetryDeadline.take(now: .now) {
      case .waiting(let delay):
        let work = makeInformationRetry(id: id)
        informationRetry = (id, work)
        return (work, delay)
      case .ready:
        informationRetry = nil
        wake = true
      case .cancelled: informationRetry = nil
      }
      return nil
    }
    if let (work, delay) = retry { enqueueInformationRetry(work, delay: delay) }
    if wake { requestInformation() }
  }
  private func enqueueInformationRetry(_ work: DispatchWorkItem, delay: Duration) {
    let parts = delay.components
    let seconds = Double(parts.seconds) + Double(parts.attoseconds) / 1e18
    DispatchQueue.global().asyncAfter(deadline: .now() + seconds, execute: work)
  }
  func requestInformation() {
    let driver = lock.withLock {
      informationRequested = true
      lock.broadcast()
      return input
    }
    events.wake()
    driver?.interrupt()
  }

  func configureBroadcast(_ command: BroadcastCommand) {
    let driver = lock.withLock {
      broadcastCommand = command
      lock.broadcast()
      return input
    }
    events.wake()
    driver?.interrupt()
  }

  func configureMMTApplication(_ observation: MMTApplicationReception?) {
    let driver = lock.withLock {
      mmtApplication = observation
      mmtApplicationRevision &+= 1
      lock.broadcast()
      return input
    }
    events.wake()
    driver?.interrupt()
  }

  func start(
    source: PreparedSource, purpose: OpenPurpose, service: PlaybackServiceSelector,
    generation: UInt64,
    seek: RecordingSeekTarget? = nil
  ) {
    lock.lock()
    guard task == nil, !cancelled else {
      lock.unlock()
      return
    }
    task = Task {
      let opened: Result<OpenedMediaInput, Error>
      do {
        let primary = try await source.open(
          purpose: purpose, seek: seek,
          initializationByteLimit: Int(
            limits.maxPrepareBytes
              + min(limits.maxPrepareBytes, UInt64(MediaTransport.probePrefixBytes))))
        lock.withLock { input = primary.driver }
        let acquired: OpenedMediaInput = try await withCheckedThrowingContinuation { continuation in
          queue.async { [self] in
            do {
              guard !isCancelled else { throw InputFailure.cancelled }
              continuation.resume(
                returning: try acquire(
                  primary, prepared: source,
                  service: service, generation: generation, seek: seek))
            } catch { continuation.resume(throwing: error) }
          }
        }
        if purpose != .recordingSeek {
          try await prepareTimingInput(source, primary: acquired, service: service)
        }
        opened = .success(acquired)
      } catch {
        lock.withLock { input }?.cancel()
        opened = .failure(error)
      }
      await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
        queue.async { [self] in
          defer {
            lock.withLock { mmtApplication }?.finish()
            events.cancel()
            continuation.resume()
          }
          switch opened {
          case .success(let opened):
            lock.withLock { input = opened.driver }
            guard !isCancelled else {
              opened.driver.cancel()
              return
            }
            run(
              opened: opened, prepared: source, service: service,
              generation: generation, seek: seek)
          case .failure(let original):
            guard !isCancelled else { return }
            let detail = original as? MediaOpenFailure
            let error = detail?.error ?? original
            let failure: PlaybackFailure
            if let acquisition = error as? MediaInputFailure {
              failure =
                acquisition.failure
                ?? self.failureOpeningMedia(
                  acquisition.status, report: acquisition.report, service: service)
              var summary = KirinoAcquisitionSummary()
              summary.observation = acquisition.report.selection.observation
              summary.selection = acquisition.report.selection
              summary.terminal_status = acquisition.status
              information?.publish(
                NativeInformationPublication(
                  generation: generation,
                  summary: summary, format: InputFormatInformation(acquisition.report.input),
                  time: RecordingTimeInformation(.init()), si: nil, clock: nil,
                  capabilities: source.capabilities(
                    for: acquisition.raw, format: acquisition.report.input),
                  connection: acquisition.raw.connection))
            } else if let playback = error as? PlaybackFailure {
              failure = playback
            } else if let dvr = error as? DVRFailure {
              failure = .dvr(dvr)
            } else if error is HTTPOpenFailure {
              failure = .failed(code: Int32(KIRINO_IO_ERROR.rawValue))
            } else if let inputFailure = error as? InputFailure {
              switch inputFailure {
              case .cancelled: failure = .cancelled
              case .sourceChanged: failure = .sourceChanged
              case .resourceLimit: failure = .limit
              case .unsupported: failure = .unsupported
              case .noMemory, .invalidRequest, .notOpen, .ioError, .readerFellBehind:
                failure = .failed(code: Int32(inputFailure.status.rawValue))
              }
            } else {
              failure =
                error is CancellationError
                ? .cancelled : .failed(code: Int32(KIRINO_IO_ERROR.rawValue))
            }
            _ = events.send(
              .failed(
                failure, generation: generation,
                diagnostic: PlaybackDiagnostic(
                  code: failure.diagnostic.code, recoverable: false,
                  cause: failure.diagnostic.cause,
                  origin: error is DVRFailure ? .dvrInput : .workerOpen,
                  context: .init(
                    generation: generation,
                    nativeStatus: ((error as? MediaInputFailure)?.status ?? detail?.nativeStatus)
                      .map { Int32($0.rawValue) },
                    platformError: (error as? HTTPOpenFailure)?.platformError
                      ?? (error as? MediaInputFailure)?.platformError,
                    inputFailure: error as? InputFailure,
                    openPhase: detail?.phase ?? (error as? MediaInputFailure)?.phase ?? .inputOpen),
                  dvrContext: failure.diagnostic.dvrContext)))
          }
        }
      }
    }
    lock.unlock()
  }

  func cancel() {
    lock.lock()
    cancelled = true
    informationRetry?.work.cancel()
    informationRetry = nil
    informationRetryDeadline.cancel()
    let driver = input
    let broadcast = broadcastCommand
    let application = mmtApplication
    let probe = pendingTiming?.opened.driver
    pendingTiming = nil
    let activeProbe = activeTiming
    let task = task
    lock.broadcast()
    lock.unlock()
    if let broadcast { broadcast.control.retire(broadcast) }
    application?.finish()
    driver?.cancel()
    probe?.cancel()
    activeProbe?.cancel()
    events.cancel()
    task?.cancel()
  }
  func join() async {
    await lock.withLock { task }?.value
    await lock.withLock { input }?.join()
  }
  deinit { cancel() }

  private func prepareTimingInput(
    _ prepared: PreparedSource, primary: OpenedMediaInput, service: PlaybackServiceSelector
  ) async throws {
    guard primary.transport == .ts || primary.transport == .mmt else { return }
    guard !prepared.isDVR, primary.dvrClock == nil else { return }
    let raw = primary.driver.capabilities
    guard raw.finite, raw.seekable, raw.length != nil, !isCancelled
    else { return }
    let deadline =
      ContinuousClock.now
      + .milliseconds(
        Int(
          min(
            primary.info.remaining_prepare_milliseconds, UInt32(KIRINO_RECORDING_PROBE_MILLISECONDS)
          )))
    do {
      let opened = try await withThrowingTaskGroup(of: OpenedRawInput.self) { group in
        group.addTask { try await prepared.openDurationProbe(for: primary.raw) }
        group.addTask {
          try await Task.sleep(until: deadline, clock: .continuous)
          throw TimingTimeout()
        }
        defer { group.cancelAll() }
        return try await group.next()!
      }
      let analysis = try NativeAnalysis(
        identity: opened.identity, transport: primary.transport, service: service,
        observeClock: false)
      let stored = lock.withLock {
        guard !cancelled, ContinuousClock.now < deadline else { return false }
        pendingTiming = TimingInput(opened: opened, deadline: deadline, analysis: analysis)
        return true
      }
      if !stored {
        opened.driver.cancel()
        if !isCancelled { lock.withLock { timingOpenFailure = KIRINO_TIME_DEADLINE } }
      }
    } catch InputFailure.sourceChanged { throw InputFailure.sourceChanged } catch {
      if isCancelled || Task.isCancelled { throw InputFailure.cancelled }
      lock.withLock {
        timingOpenFailure =
          error is TimingTimeout ? KIRINO_TIME_DEADLINE : KIRINO_TIME_IO_FAILURE
      }
    }
  }
  private func recordingTime(_ worker: OpaquePointer) -> KirinoRecordingTimeInfo {
    var value = KirinoRecordingTimeInfo()
    kirino_apple_worker_time_info(worker, &value)
    if value.confidence == KIRINO_DURATION_UNKNOWN,
      value.reason == KIRINO_TIME_INCOMPLETE || value.reason == KIRINO_TIME_NO_TIMESTAMPS,
      let reason = lock.withLock({ timingOpenFailure })
    {
      value.reason = reason
      value.probe_status = reason == KIRINO_TIME_DEADLINE ? KIRINO_LIMIT : KIRINO_IO_ERROR
    }
    return value
  }
  private func openNative(
    _ opened: OpenedMediaInput, worker: inout OpaquePointer?,
    report: inout KirinoDemuxOpenInfo, failure: inout KirinoAppleFailureDetail
  ) throws -> KirinoStatus {
    let pending = lock.withLock {
      let result = pendingTiming
      pendingTiming = nil
      activeTiming = result?.opened.driver
      return result
    }
    defer {
      pending?.opened.driver.cancel()
      lock.withLock { activeTiming = nil }
    }
    guard let pending, ContinuousClock.now < pending.deadline else {
      if pending != nil { lock.withLock { timingOpenFailure = KIRINO_TIME_DEADLINE } }
      return opened.consume(worker: &worker, report: &report, failure: &failure)
    }
    let native = try NativeInput(pending.opened.driver)
    defer { withExtendedLifetime(native) {} }
    var probe = native.source
    let remaining = ContinuousClock.now.duration(to: pending.deadline).components
    let ms = remaining.seconds * 1000 + remaining.attoseconds / 1_000_000_000_000_000
    guard ms > 0 else { return opened.consume(worker: &worker, report: &report, failure: &failure) }
    var config = KirinoRecordingProbeConfig()
    config.observer = pending.analysis.handle
    config.source_consistency_checked = true
    config.max_milliseconds = UInt32(min(Int64(KIRINO_RECORDING_PROBE_MILLISECONDS), ms))
    let status = withUnsafePointer(to: &probe) { pointer in
      withUnsafePointer(to: &config) { configuration in
        opened.consume(
          probe: pointer, probeConfig: configuration,
          worker: &worker, report: &report, failure: &failure)
      }
    }
    if let worker, ContinuousClock.now >= pending.deadline {
      var result = KirinoRecordingTimeInfo()
      kirino_apple_worker_time_info(worker, &result)
      if result.read_count == 0 { lock.withLock { timingOpenFailure = KIRINO_TIME_DEADLINE } }
    }
    return status
  }

  private func acquire(
    _ opened: OpenedRawInput, prepared: PreparedSource,
    service: PlaybackServiceSelector, generation: UInt64,
    seek: RecordingSeekTarget?
  ) throws -> OpenedMediaInput {
    var config = KirinoAppleWorkerConfig()
    config.caption_budget = captionBudget?.native
    config.commercial_detector = commercialDetector?.native
    config.video_budget = videoImageBudget?.native
    config.worker_generation = generation
    config.demux.selection = service.native
    config.demux.observe_track_bitrates = true
    config.demux.max_prepare_bytes = limits.maxPrepareBytes
    config.demux.max_recovery_bytes = limits.maxRecoveryBytes
    config.demux.max_prepare_milliseconds = limits.maxPrepareMilliseconds
    config.demux.max_recovery_milliseconds = limits.maxRecoveryMilliseconds
    if seek != nil, case .http(let request) = prepared.source, request.kind == .recording {
      config.seek_read_milliseconds = limits.maxPrepareMilliseconds
    }
    config.decode.video_path = KIRINO_DECODE_PREFER_HARDWARE
    config.decode.max_frame_bytes = limits.maxMediaBytes
    config.max_video_packet_bytes = limits.maxVideoPacketBytes
    config.max_audio_packet_bytes = limits.maxAudioPacketBytes
    config.max_packet_count = limits.maxPacketCount
    config.max_video_recovery_bytes = limits.maxVideoRecoveryBytes
    config.max_kd_frames = limits.maxKDFrames
    config.max_kd_bytes = limits.maxKDBytes
    config.deinterlace = deinterlace.native
    if var clock = opened.dvrClock?.native {
      config.start_mode = KIRINO_APPLE_START_POSITIONED_DVR
      return try withUnsafePointer(to: &clock) {
        config.demux.dvr_clock = $0
        return try OpenedMediaInput(raw: opened, prepared: prepared, config: &config)
      }
    }
    if let seek {
      config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
      config.seek_preroll_milliseconds = limits.seekPrerollMilliseconds
      switch seek {
      case .mediaTime(let time):
        if case .http(let request) = prepared.source, request.kind == .recording {
          config.seek_lookup_milliseconds = limits.maxPrepareMilliseconds
        }
        config.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
        config.seek_target.media_time = KirinoTime(
          value: time.value, timescale: time.timescale, epoch: 0, valid: time.valid)
      case .byteOffset(let offset, _):
        config.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
        config.seek_target.physical_byte = offset
        if let timeline = prepared.mmtTimelineOrigin {
          config.demux.has_mmt_timeline_origin = true
          config.demux.mmt_timeline_origin_us = timeline
        }
        if case .http = prepared.source { config.initialize_at_byte_seek = true }
      case .estimatedMediaTime(let time, let offset, let allowance):
        config.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
        config.seek_target.physical_byte = offset
        config.seek_target.media_time = KirinoTime(
          value: time.value, timescale: time.timescale, epoch: 0, valid: time.valid)
        config.seek_target.trim_read_bytes = allowance
        if let timeline = prepared.mmtTimelineOrigin {
          config.demux.has_mmt_timeline_origin = true
          config.demux.mmt_timeline_origin_us = timeline
        }
        if case .http = prepared.source { config.initialize_at_byte_seek = true }
      }
    }
    return try OpenedMediaInput(raw: opened, prepared: prepared, config: &config)
  }

  private func run(
    opened: OpenedMediaInput, prepared: PreparedSource, service: PlaybackServiceSelector,
    generation: UInt64,
    seek: RecordingSeekTarget?
  ) {
    do {
      var handledBroadcast: UInt64 = 0
      if let command = lock.withLock({ broadcastCommand }) {
        let collector = command.control.native(for: command)
        let request = command.request.valid ? command.request : .disabled
        let status = request.withNative {
          kirino_analysis_set_broadcast(opened.analysis.handle, collector?.handle, &$0)
        }
        command.control.publish(command, status: status)
        handledBroadcast = command.token
      }
      defer {
        _ = kirino_analysis_set_broadcast(opened.analysis.handle, nil, nil)
        if let command = lock.withLock({ broadcastCommand }) {
          command.control.retire(command)
        }
      }
      let native = opened.native
      var worker: OpaquePointer?
      var openResult = KirinoDemuxOpenInfo()
      var openFailure = KirinoAppleFailureDetail()
      let openStatus = try openNative(
        opened, worker: &worker, report: &openResult, failure: &openFailure)
      guard openStatus == KIRINO_OK, let worker else {
        if !isCancelled {
          opened.analysis.refreshRecordingOrigin()
          var q = KirinoAcquisitionSummary()
          kirino_analysis_query(opened.analysis.handle, &q)
          let capabilities = prepared.capabilities(for: opened.raw, format: openResult.input)
          information?.publish(
            NativeInformationPublication(
              generation: generation, summary: q,
              format: InputFormatInformation(openResult.input),
              time: RecordingTimeInformation(.init()), si: nil, clock: nil,
              capabilities: capabilities,
              origin: NativeRecordingOrigin(analysis: opened.analysis.handle),
              recordingStart: {
                var v = KirinoRecordingOriginView()
                kirino_analysis_query_recording_origin(opened.analysis.handle, &v)
                return RecordingStartInformation(v)
              }(), connection: opened.connection,
              transportCapabilities: openResult.input.inner != KIRINO_INNER_UNKNOWN
                ? .init(analysis: opened.analysis.handle) : .init()))
          _ = events.send(
            .failed(
              failureOpeningMedia(
                openStatus, report: openResult,
                service: seek == nil ? service : .automatic, dvr: prepared.currentDVR),
              generation: generation,
              diagnostic: PlaybackDiagnostic(openFailure, generation: generation)))
        }
        return
      }
      defer {
        kirino_apple_worker_destroy(worker)
        withExtendedLifetime(native) {}
      }
      guard let catalog = kirino_apple_worker_media_catalog(worker) else {
        throw InputFailure.ioError
      }
      var format = KirinoInputInfo()
      kirino_apple_worker_input_info(worker, &format)
      var time = recordingTime(worker)
      var capabilities = prepared.capabilities(for: opened.raw, format: format, time: time)
      var reportedCapabilities = capabilities
      let summary = copyCatalog(catalog, capabilities: capabilities)
      kirino_media_catalog_release(catalog)
      var attachedApplication: (observation: MMTApplicationReception, service: PlaybackServiceID)?
      var handledApplicationRevision: UInt64 = 0
      func detachApplication() {
        if attachedApplication != nil {
          _ = kirino_analysis_set_mmt_application_data(opened.analysis.handle, nil, .init())
          attachedApplication = nil
        }
      }
      defer { detachApplication() }
      func applyApplicationSelection(_ q: KirinoAcquisitionSummary) {
        let (requested, revision) = lock.withLock { (mmtApplication, mmtApplicationRevision) }
        handledApplicationRevision = revision
        if let current = attachedApplication, current.observation !== requested {
          detachApplication()
        }
        guard let requested else { return }
        guard opened.transport == .mmt, !prepared.isDVR else {
          requested.finish(.unsupported)
          return
        }
        let selected = q.selection.selected_service
        let source = opened.sourceID.value
        let service: PlaybackServiceID? =
          q.selection.acquisition.state == KIRINO_ACQUISITION_AVAILABLE
            && q.observation.source.value == source
            && q.selection.observation.source.value == source
            && selected.source.value == source && selected.value != 0
          ? PlaybackServiceID(selected) : nil
        if let current = attachedApplication {
          if service != current.service {
            current.observation.finish(.stale)
            detachApplication()
          }
          return
        }
        guard requested.isPending, let service else { return }
        let status = kirino_analysis_set_mmt_application_data(
          opened.analysis.handle, requested.handle, selected)
        guard status == KIRINO_OK else {
          requested.finish(MMTApplicationDataError(status))
          return
        }
        attachedApplication = (requested, service)
        requested.attached()
      }
      var retainedSI: NativeSIInformation?
      var retainedClock: NativeCorrelation?
      var lastSummary = KirinoAcquisitionSummary()
      var attemptedSI = false
      var attemptedClock = false
      var lastInformation = ContinuousClock.now - .seconds(1)
      var lastSIAttempt = lastInformation
      var lastClockAttempt = lastInformation
      var lastOriginRefresh = lastInformation
      func publishInformation(force: Bool = false) {
        if opened.analysis.observesDVRRecordingOrigin
          && lastOriginRefresh.duration(to: .now) >= .milliseconds(100)
        {
          opened.analysis.refreshRecordingOrigin()
          lastOriginRefresh = .now
        }
        var q = KirinoAcquisitionSummary()
        guard kirino_apple_worker_query_analysis(worker, &q) == KIRINO_OK else { return }
        applyApplicationSelection(q)
        let changed =
          !attemptedSI
          || q.observation.acquisition_epoch != lastSummary.observation.acquisition_epoch
          || q.typed_content_revision != lastSummary.typed_content_revision
          || q.state_revision != lastSummary.state_revision
          || q.program_history_revision != lastSummary.program_history_revision
          || ServiceSelectionInformation(q.selection)
            != ServiceSelectionInformation(lastSummary.selection)
        guard force || changed || lastInformation.duration(to: .now) >= .milliseconds(100)
        else { return }
        lastInformation = .now
        if changed
          || retainedSI == nil
            && lastSIAttempt.duration(to: .now) >= .milliseconds(100)
        {
          attemptedSI = true
          lastSIAttempt = .now
          var p: OpaquePointer?
          retainedSI =
            kirino_apple_worker_analysis_snapshot(worker, 0, &p) == KIRINO_OK
            ? p.map { NativeSIInformation(adopting: $0) } : nil
        }
        if !attemptedClock
          || q.clock_mapping_revision != lastSummary.clock_mapping_revision
          || retainedClock == nil
            && lastClockAttempt.duration(to: .now) >= .milliseconds(100)
        {
          attemptedClock = true
          lastClockAttempt = .now
          var p: OpaquePointer?
          retainedClock =
            kirino_analysis_clock_publication(opened.analysis.handle, &p) == KIRINO_OK
            ? p.map { NativeCorrelation(adopting: $0) } : nil
        }
        lastSummary = q
        information?.publish(
          NativeInformationPublication(
            generation: generation, summary: q, format: InputFormatInformation(format),
            time: RecordingTimeInformation(time), si: retainedSI, clock: retainedClock,
            capabilities: capabilities,
            origin: NativeRecordingOrigin(analysis: opened.analysis.handle),
            recordingStart: {
              var v = KirinoRecordingOriginView()
              kirino_analysis_query_recording_origin(opened.analysis.handle, &v)
              return RecordingStartInformation(v)
            }(), connection: opened.connection,
            transportCapabilities: format.inner != KIRINO_INNER_UNKNOWN
              ? .init(analysis: opened.analysis.handle) : .init(),
            mmtTimelineOrigin: {
              var origin: Int64 = 0
              return kirino_apple_worker_mmt_timeline_origin(worker, &origin) == KIRINO_OK
                ? origin : nil
            }()))
      }
      var sentSeekStart = false
      if seek == nil { prepared.enablePlaybackReadRecovery(for: opened.raw) }
      publishInformation(force: true)
      defer {
        opened.analysis.refreshRecordingOrigin()
        publishInformation(force: true)
      }
      guard events.send(.catalog(summary, generation: generation)) else { return }
      var captionHandles = (0..<kirino_apple_worker_caption_count(worker)).compactMap {
        kirino_apple_worker_caption_at(worker, $0)
      }
      var captions: CaptionTimeline? =
        captionHandles.isEmpty ? nil : CaptionTimeline(adopting: captionHandles)
      var captionStoreRevision = kirino_apple_worker_caption_revision(worker)
      if let captions {
        guard events.send(.captions(captions, generation: generation)) else { return }
      }
      var handled: AudioSelectionCommand?
      var handledVideo: VideoSelectionCommand?
      var lastVideoResult: TrackSelectionResult?
      var lastResult: TrackSelectionResult?
      func publishSelection() {
        var video = KirinoSelectionResult()
        kirino_apple_worker_video_selection(worker, &video)
        let copiedVideo = TrackSelectionResult(video)
        if copiedVideo != lastVideoResult {
          lastVideoResult = copiedVideo
          _ = events.selections.send(.videoSelection(copiedVideo, generation: generation))
        }
        var result = KirinoSelectionResult()
        kirino_apple_worker_audio_selection(worker, &result)
        let copied = TrackSelectionResult(result)
        if copied != lastResult {
          lastResult = copied
          _ = events.selections.send(.audioSelection(copied, generation: generation))
        }
      }
      func waitForControl() {
        kirino_apple_worker_suspend_read_deadline(worker, true)
        lock.lock()
        while !cancelled && !informationRequested && audioSelection == handled
          && videoSelection == handledVideo
          && (broadcastCommand?.token ?? 0) == handledBroadcast
          && mmtApplicationRevision == handledApplicationRevision
        { lock.wait() }
        lock.unlock()
        kirino_apple_worker_suspend_read_deadline(worker, false)
      }
      func processSelections() {
        while !isCancelled {
          lock.withLock { informationRequested = false }
          if let command = lock.withLock({ broadcastCommand }),
            command.token != handledBroadcast
          {
            let collector = command.control.native(for: command)
            let request = command.request.valid ? command.request : .disabled
            let status = request.withNative {
              kirino_apple_worker_set_broadcast(worker, collector?.handle, &$0)
            }
            command.control.publish(command, status: status)
            handledBroadcast = command.token
          }
          publishInformation()
          let command = lock.withLock { audioSelection }
          if let command, command != handled {
            handled = command
            var request = command.native
            var result = KirinoSelectionResult()
            let status = kirino_apple_worker_select_audio(worker, &request, &result)
            if status == KIRINO_OK {
              publishSelection()
            } else {
              let rejected = TrackSelectionResult(
                sourceID: command.sourceID,
                requestRevision: command.requestRevision,
                appliedRevision: command.requestRevision,
                outputRevision: lastResult?.outputRevision ?? 0, appliedTrack: nil,
                availability: .unavailable, reason: .commandRejected(SelectionFailureStatus(status))
              )
              _ = events.selections.send(
                .audioSelection(rejected, generation: generation))
            }
          }
          let videoCommand = lock.withLock { videoSelection }
          if let videoCommand, videoCommand != handledVideo {
            handledVideo = videoCommand
            var request = videoCommand.native
            var result = KirinoSelectionResult()
            let status = kirino_apple_worker_select_video(worker, &request, &result)
            if status == KIRINO_OK {
              publishSelection()
            } else {
              let rejected = TrackSelectionResult(
                sourceID: videoCommand.sourceID,
                requestRevision: videoCommand.requestRevision,
                appliedRevision: videoCommand.requestRevision,
                outputRevision: lastVideoResult?.outputRevision ?? 0,
                appliedTrack: nil,
                availability: .unavailable, reason: .commandRejected(SelectionFailureStatus(status))
              )
              _ = events.selections.send(
                .videoSelection(rejected, generation: generation))
            }
          }
          guard kirino_apple_worker_waiting_for_selection(worker) else { return }
          waitForControl()
        }
      }
      events.serviceControl = processSelections
      native.onControl = processSelections
      defer {
        events.serviceControl = nil
        native.onControl = nil
      }
      processSelections()
      publishSelection()
      var rejectedCaptions: UInt64 = 0
      var catalogRevision = kirino_apple_worker_media_catalog_revision(worker)
      var progressGate = WorkerProgressGate()
      var bitrateBuffer = [KirinoTrackBitrate](
        repeating: KirinoTrackBitrate(), count: Int(KIRINO_MAX_TRACK_BITRATES))
      var nextStatisticsUpdate = ContinuousClock.now
      var statisticsScope: (epoch: UInt64, catalogRevision: UInt64)?
      var statisticsDirty = true

      func publishStatistics(at time: ContinuousClock.Instant) {
        let snapshot = bitrateBuffer.withUnsafeMutableBufferPointer {
          buffer -> WorkerPlaybackStatistics in
          var native = KirinoApplePlaybackStatistics()
          let count = kirino_apple_worker_playback_statistics(
            worker, &native, buffer.baseAddress, buffer.count)
          return WorkerPlaybackStatistics(
            generation: generation, native: native, deinterlace: deinterlace,
            trackBitrates: buffer.prefix(count).map(TrackBitrate.init))
        }
        lock.withLock { statisticsSnapshot = snapshot }
        statisticsScope = (snapshot.nativeEpoch, snapshot.catalogRevision)
        statisticsDirty = false
        nextStatisticsUpdate = time + .milliseconds(250)
      }
      /// Hands the worker's ready offers to the session. Nil when the session stopped.
      func deliver(_ view: KirinoAppleStepView) throws -> Bool? {
        var transferred = false
        for offer in [view.audio, view.video] where offer.available {
          let kind: PlaybackTrack.Kind =
            offer.media.kind == KIRINO_MEDIA_AUDIO ? .audio : .video
          let key = MediaDeliveryKey(
            generation: generation, epoch: offer.media.epoch,
            revision: kind == .audio
              ? offer.media.audio_revision : offer.media.video_revision,
            sequence: offer.sequence, kind: kind)
          guard
            let reservation = events.admission.reserve(
              key, bytes: offer.media.byte_count,
              presentationTime: PlaybackTime(
                value: offer.pts.value, timescale: offer.pts.timescale,
                epoch: offer.media.epoch, valid: offer.pts.valid),
              duration: PlaybackTime(
                value: offer.duration.value, timescale: offer.duration.timescale,
                epoch: offer.media.epoch, valid: offer.duration.valid))
          else { continue }
          var raw: OpaquePointer?
          let received = kirino_apple_worker_receive(
            worker, offer.media.kind, offer.sequence, &raw)
          guard received == KIRINO_OK, let raw else {
            reservation.release()
            continue
          }
          defer { kirino_apple_media_release(raw) }
          let media: OwnedMedia? = autoreleasepool {
            guard let sample = kirino_apple_media_sample(raw) else { return nil }
            return OwnedMedia(
              sample: sample, kind: kind,
              trackID: PlaybackTrackID(offer.media.track_id),
              nativeEpoch: offer.media.epoch,
              formatID: offer.media.format_id, bytes: offer.media.byte_count,
              audioRevision: offer.media.audio_revision,
              videoRevision: offer.media.video_revision,
              workerGeneration: generation,
              sampleID: kind == .video
                ? VideoSampleIdentity(
                  serial: offer.media.video_sample_serial,
                  decodedFrameSerial: offer.media.video_frame_serial,
                  outputIndex: offer.media.video_output_index) : nil,
              clockProof: NativeClockProof(media: raw),
              sourceStamp: MediaSourceStamp(
                offer.media.source_position,
                workerGeneration: generation, nativeEpoch: offer.media.epoch,
                trackRevision: kind == .video
                  ? offer.media.video_revision : offer.media.audio_revision,
                pts: PlaybackTime(
                  value: offer.pts.value, timescale: offer.pts.timescale, epoch: offer.media.epoch,
                  valid: offer.pts.valid),
                duration: PlaybackTime(
                  value: offer.duration.value, timescale: offer.duration.timescale,
                  epoch: offer.media.epoch, valid: offer.duration.valid)),
              staging: reservation,
              videoSoftwareDecoded: offer.media.video_software_decoded)
          }
          guard let media else {
            reservation.release()
            throw InputFailure.ioError
          }
          guard events.send(.media(media, generation: generation)) else { return nil }
          transferred = true
        }
        return transferred
      }
      func demand() -> KirinoAppleDemand {
        let position = events.admission.position
        return KirinoAppleDemand(
          audio: events.admission.wants(.audio), video: events.admission.wants(.video),
          position: KirinoTime(
            value: position.value, timescale: position.timescale,
            epoch: position.epoch, valid: position.valid))
      }
      // A step reading input waits until a bursty live source sends again; meanwhile
      // decode what the worker holds and deliver it, so video keeps up with the clock.
      native.whileWaiting = {
        var current = demand()
        var view = KirinoAppleStepView()
        guard kirino_apple_worker_service(worker, &current, &view) != KIRINO_UNSUPPORTED
        else { return }
        _ = try? deliver(view)
      }
      defer { native.whileWaiting = nil }
      #if DEBUG
        var diagnosticAt: UInt64 = 0
        var diagnosticEpoch: UInt64?
      #endif
      while !isCancelled {
        processSelections()
        if isCancelled { return }
        var view = KirinoAppleStepView()
        var demand = demand()
        lock.withLock { reachedEnd = false }
        kirino_apple_worker_suspend_read_deadline(worker, !demand.audio && !demand.video)
        let status = kirino_apple_worker_step(worker, &demand, &view)
        #if DEBUG
          let now = diagnosticUptime()
          if now - diagnosticAt >= 1_000_000_000 || diagnosticEpoch != view.epoch
            || status != KIRINO_OK && status != KIRINO_AGAIN
          {
            var value = WorkerDiagnosticSnapshot(observedAt: now)
            value.generation = generation
            value.nativeEpoch = view.epoch
            value.inputBytes = view.input_bytes
            value.producedVideo = view.produced_video_frames
            value.producedAudio = view.produced_audio_buffers
            value.discardedVideo = view.discarded_video_offers
            value.invalidData = view.invalid_data
            value.videoOverflows = view.video_overflows
            value.recoveryLimits = view.video_recovery_limits
            value.videoPacketBytes = view.video_packet_bytes
            value.audioPacketBytes = view.audio_packet_bytes
            value.videoPacketCount = view.video_packet_count
            value.audioPacketCount = view.audio_packet_count
            value.pendingVideoInput = view.pending_video_input
            value.kdIntervals = view.kd_intervals
            value.videoDrained = view.video_drained
            diagnosticMailbox.publish(value)
            diagnosticAt = now
            diagnosticEpoch = view.epoch
          }
        #endif
        if !sentSeekStart && view.seek_start.kind == KIRINO_APPLE_SEEK_SAMPLE {
          let start = view.seek_start
          sentSeekStart = true
          prepared.enablePlaybackReadRecovery(for: opened.raw)
          _ = events.send(
            .seekPrepared(
              .sample(
                MediaSourceStamp(
                  start.source_position,
                  workerGeneration: generation, nativeEpoch: view.epoch,
                  trackRevision: start.track_revision, pts: PlaybackTime(start.pts),
                  duration: PlaybackTime(start.duration))), generation: generation))
        }
        if !sentSeekStart && view.seek_start.kind == KIRINO_APPLE_SEEK_END {
          sentSeekStart = true
          prepared.enablePlaybackReadRecovery(for: opened.raw)
          _ = events.send(.seekPrepared(.end, generation: generation))
        }
        time = recordingTime(worker)
        capabilities = prepared.capabilities(for: opened.raw, format: format, time: time)
        // Live input moves its read position on every pass. Published information carries it.
        if !capabilities.differsOnlyInReadProgress(from: reportedCapabilities) {
          reportedCapabilities = capabilities
          guard events.send(.capabilities(capabilities, generation: generation)) else {
            return
          }
        }
        let storeRevision = kirino_apple_worker_caption_revision(worker)
        if storeRevision != captionStoreRevision {
          captionStoreRevision = storeRevision
          let next = (0..<kirino_apple_worker_caption_count(worker)).compactMap {
            kirino_apple_worker_caption_at(worker, $0)
          }
          if next == captionHandles {
            for handle in next { kirino_apple_captions_release(handle) }
          } else {
            captionHandles = next
            captions = next.isEmpty ? nil : CaptionTimeline(adopting: next)
            rejectedCaptions = 0
            guard events.send(.captions(captions, generation: generation)) else { return }
          }
        }
        let revision = kirino_apple_worker_media_catalog_revision(worker)
        if revision != catalogRevision {
          catalogRevision = revision
          guard let catalog = kirino_apple_worker_media_catalog(worker) else {
            throw InputFailure.ioError
          }
          let updated = copyCatalog(catalog, capabilities: capabilities)
          kirino_media_catalog_release(catalog)
          guard events.send(.catalog(updated, generation: generation)) else { return }
        }
        if let stats = captions?.stats, stats.rejected > rejectedCaptions {
          rejectedCaptions = stats.rejected
          let diagnostic = PlaybackDiagnostic.captionRejected(
            stats.last_status, generation: generation)
          guard events.send(.diagnostic(diagnostic, generation: generation)) else {
            return
          }
        }
        publishInformation(force: status == KIRINO_END || status == KIRINO_OK)
        publishSelection()
        let statisticsNow = ContinuousClock.now
        statisticsDirty = statisticsDirty || view.did_work
        if statisticsScope?.epoch != view.epoch
          || statisticsScope?.catalogRevision != catalogRevision
          || statisticsDirty && statisticsNow >= nextStatisticsUpdate
          || (status != KIRINO_OK && status != KIRINO_AGAIN)
        {
          publishStatistics(at: statisticsNow)
        }
        let progress = WorkerProgress(
          seekRate: RecordingSeekRate(view.seek_rate, generation: generation),
          epoch: view.epoch, audioDrained: view.audio_drained,
          videoDrained: view.video_drained, inputBytes: view.input_bytes,
          audioRevision: lastResult?.outputRevision ?? 0,
          videoRevision: lastVideoResult?.outputRevision ?? 0,
          videoOverflows: view.video_overflows, metrics: WorkerMetrics(view),
          epochStart: PlaybackTime(
            value: view.epoch_start.value,
            timescale: view.epoch_start.timescale,
            epoch: view.epoch, valid: view.epoch_start.valid))
        if progressGate.consider(progress, now: .now) {
          guard events.send(.progress(progress, generation: generation)) else { return }
        }
        guard let transferred = try deliver(view) else { return }
        if status == KIRINO_AGAIN || status == KIRINO_OK {
          if !transferred && !view.did_work {
            if statisticsDirty { publishStatistics(at: .now) }
            events.admission.wait()
          }
          continue
        } else if status == KIRINO_INVALID_DATA {
          guard
            events.send(
              .diagnostic(
                PlaybackDiagnostic(view.failure, generation: generation, recoverable: true),
                generation: generation))
          else { return }
        } else {
          if status == KIRINO_END {
            if let held = progressGate.flush(now: .now) {
              guard events.send(.progress(held, generation: generation)) else { return }
            }
            lock.withLock { reachedEnd = true }
            let endedAudio = lastResult?.outputRevision
            let endedVideo = lastVideoResult?.outputRevision
            guard
              events.send(
                .ended(
                  generation: generation, audioRevision: endedAudio,
                  videoRevision: endedVideo))
            else { return }
            if endedAudio != lastResult?.outputRevision
              || endedVideo != lastVideoResult?.outputRevision
            {
              continue
            }
            waitForControl()
            continue
          } else if !isCancelled {
            _ = events.send(
              .failed(
                failure(status, dvr: prepared.currentDVR), generation: generation,
                diagnostic: PlaybackDiagnostic(view.failure, generation: generation),
                worker: PlaybackWorkerFailureState(view)))
          }
          return
        }
      }
    } catch {
      if !isCancelled {
        _ = events.send(
          .failed(
            .failed(code: Int32(KIRINO_IO_ERROR.rawValue)), generation: generation,
            diagnostic: PlaybackDiagnostic(
              nativeStatus: KIRINO_IO_ERROR,
              origin: .workerStep, generation: generation)))
      }
    }
  }

  private func failureOpeningMedia(
    _ status: KirinoStatus, report: KirinoDemuxOpenInfo, service: PlaybackServiceSelector,
    dvr: DVRPlaybackSource? = nil
  ) -> PlaybackFailure {
    if dvr == nil, status == KIRINO_UNSUPPORTED, service != .automatic {
      if report.selection.acquisition.state == KIRINO_ACQUISITION_STALE {
        return .unavailableService
      }
      var input = report.input
      if kirino_demux_input_support(&input) == KIRINO_DEMUX_INPUT_SUPPORTED,
        report.selection.selected_service.value == 0
      {
        return .unavailableService
      }
    }
    return failure(status, dvr: dvr, dvrStage: .readerCreate)
  }

  private func failure(
    _ status: KirinoStatus, dvr: DVRPlaybackSource? = nil,
    dvrStage: DVRFailureStage = .readerRead
  ) -> PlaybackFailure {
    if let dvr {
      let reason = kirino_dvr_reader_reason(dvr.reader.handle)
      if reason != KIRINO_DVR_AVAILABLE {
        let state = dvr.scope.statusValue()
        let end = state.last_history_end
        let matches =
          end.dvr_id == dvr.requested.native.dvr_id
          && end.dvr_id == state.dvr_id
          && end.reception_id == state.reception_id
          && end.connection_revision == state.connection_revision
        return .dvr(
          .rejected(
            DVRReason(reason), operation: .reader, stage: dvrStage,
            history: matches ? DVRHistoryEnd(end) : nil,
            nativeStatus: Int32(status.rawValue)))
      }
      return .dvr(
        .init(
          context: .init(
            operation: .reader, stage: dvrStage,
            cause: .native(status: Int32(status.rawValue), reason: nil))))
    }
    return switch status {
    case KIRINO_CANCELLED: .cancelled
    case KIRINO_SOURCE_CHANGED: .sourceChanged
    case KIRINO_UNSUPPORTED: .unsupported
    case KIRINO_LIMIT: .limit
    default: .failed(code: Int32(status.rawValue))
    }
  }

  private func copyCatalog(_ catalog: OpaquePointer, capabilities: InputCapabilitySnapshot)
    -> PlaybackCatalog
  {
    PlaybackCatalog(native: catalog, capabilities: capabilities)
  }
}

final class PlaybackIntent: @unchecked Sendable {
  private let lock = NSLock()
  private var desired: Double = 0
  private var desiredVolume: Float = 1
  private var desiredMuted = false
  var rate: Double { lock.withLock { desired } }
  func update(rate: Double) { lock.withLock { desired = rate } }
  var volume: (value: Float, muted: Bool) { lock.withLock { (desiredVolume, desiredMuted) } }
  func update(volume: Float) { lock.withLock { desiredVolume = volume } }
  func update(muted: Bool) { lock.withLock { desiredMuted = muted } }
}

class AcknowledgedEvents<Element: Sendable>: AsyncSequence, @unchecked Sendable {
  struct AsyncIterator: AsyncIteratorProtocol {
    let channel: AcknowledgedEvents<Element>
    mutating func next() async -> Element? { await channel.next() }
  }
  func makeAsyncIterator() -> AsyncIterator { AsyncIterator(channel: self) }
  private let condition = NSCondition()
  private var pending: Element?
  private var delivered = false
  private var receiver: CheckedContinuation<Element?, Never>?
  private var closed = false
  private var controlSerial: UInt64 = 0
  private var servicedSerial: UInt64 = 0
  // Set and invoked only on the dedicated producer. wake() never invokes it.
  var serviceControl: (() -> Void)?
  func wake() {
    condition.withLock {
      controlSerial &+= 1
      condition.broadcast()
    }
  }

  func send(_ event: Element) -> Bool {
    condition.lock()
    while pending != nil && !closed { condition.wait() }
    guard !closed else {
      condition.unlock()
      return false
    }
    pending = event
    let waiting = receiver
    receiver = nil
    delivered = waiting != nil
    condition.unlock()
    waiting?.resume(returning: event)
    condition.lock()
    while pending != nil && !closed {
      if controlSerial == servicedSerial { condition.wait() }
      servicedSerial = controlSerial
      condition.unlock()
      serviceControl?()
      condition.lock()
    }
    let accepted = !closed
    condition.unlock()
    return accepted
  }
  private func next() async -> Element? {
    await withCheckedContinuation { continuation in
      condition.lock()
      if closed {
        condition.unlock()
        continuation.resume(returning: nil)
        return
      }
      if let pending, !delivered {
        delivered = true
        condition.unlock()
        continuation.resume(returning: pending)
      } else {
        precondition(receiver == nil)
        receiver = continuation
        condition.unlock()
      }
    }
  }
  func acknowledge() {
    condition.withLock {
      pending = nil
      delivered = false
      condition.broadcast()
    }
  }
  func cancel() {
    condition.lock()
    closed = true
    pending = nil
    let waiting = receiver
    receiver = nil
    condition.broadcast()
    condition.unlock()
    waiting?.resume(returning: nil)
  }
}
final class WorkerEvents: AcknowledgedEvents<WorkerEvent>, @unchecked Sendable {
  let admission: MediaAdmission
  init(limits: PlaybackLimits = PlaybackLimits()) { admission = MediaAdmission(limits: limits) }
  let selections = AcknowledgedEvents<WorkerEvent>()
  override func cancel() {
    admission.cancel()
    selections.cancel()
    super.cancel()
  }
}

final class PlaybackWake: @unchecked Sendable {
  private let lock = NSLock()
  private var revision: UInt64 = 0
  private var waiters: [CheckedContinuation<Void, Never>] = []
  var stamp: UInt64 { lock.withLock { revision } }
  func wait(after stamp: UInt64) async {
    await withCheckedContinuation { continuation in
      lock.lock()
      if stamp != revision {
        lock.unlock()
        continuation.resume()
      } else {
        waiters.append(continuation)
        lock.unlock()
      }
    }
  }
  func signal() {
    lock.lock()
    revision &+= 1
    let ready = waiters
    waiters.removeAll()
    lock.unlock()
    for waiter in ready { waiter.resume() }
  }
}
