// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import Foundation
import KirinoAppleBridge

private final class PlaybackEventSubscribers: @unchecked Sendable {
  private let lock = NSLock()
  private var values: [UUID: AsyncStream<PlaybackEvent>.Continuation] = [:]

  func subscribe(
    state: PlaybackState, catalog: PlaybackCatalog?,
    failureReport: PlaybackFailureReport?
  ) -> AsyncStream<PlaybackEvent> {
    let (stream, subscriber) = AsyncStream.makeStream(
      of: PlaybackEvent.self, bufferingPolicy: .bufferingNewest(32))
    let id = UUID()
    subscriber.onTermination = { [weak self] _ in self?.remove(id) }
    let admitted = lock.withLock {
      guard values.count < 8 else { return false }
      values[id] = subscriber
      return true
    }
    if admitted {
      subscriber.yield(.state(state))
      if let catalog { subscriber.yield(.catalog(catalog)) }
      if let failureReport { subscriber.yield(.failure(failureReport)) }
    } else {
      subscriber.finish()
    }
    return stream
  }

  private func remove(_ id: UUID) {
    lock.withLock { _ = values.removeValue(forKey: id) }
  }

  func publish(_ event: PlaybackEvent) {
    let subscribers = lock.withLock { values.values }
    for subscriber in subscribers { subscriber.yield(event) }
  }

  deinit { for subscriber in values.values { subscriber.finish() } }
}

// Each monitor task owns its waiter. Cancelling the task interrupts either wait.
private final class PlaybackMonitorWaiter {
  #if os(macOS)
    private var timer: DispatchSourceTimer?
    private lazy var ticks = AsyncStream<Void>.makeStream(bufferingPolicy: .bufferingNewest(1))

    private func videoTimer() -> DispatchSourceTimer {
      if let timer { return timer }
      let timer = DispatchSource.makeTimerSource(
        flags: .strict, queue: .global(qos: .userInitiated))
      timer.setEventHandler { [continuation = ticks.continuation] in continuation.yield() }
      timer.activate()
      self.timer = timer
      return timer
    }

    deinit { timer?.cancel() }
  #endif

  func wait(_ interval: PlaybackMonitorInterval) async throws {
    #if os(macOS)
      if interval.protectsVideoDeadline {
        videoTimer().schedule(deadline: .now() + .milliseconds(interval.milliseconds))
        var iterator = ticks.stream.makeAsyncIterator()
        guard await iterator.next() != nil else { throw CancellationError() }
        return
      }
    #endif
    try await Task.sleep(for: .milliseconds(interval.milliseconds))
  }
}

public actor PlaybackSession {
  #if DEBUG
    private var videoDiagnosticState = SessionVideoDiagnostics()
    public func videoDiagnostics() -> AsyncStream<PlaybackVideoDiagnostic> {
      videoDiagnosticState.stream
    }
    func useManualVideoDiagnosticTicks() {
      videoDiagnosticState.manual = true
      videoDiagnosticState.task?.cancel()
      videoDiagnosticState.task = nil
    }
    var videoDiagnosticScope: PlaybackVideoDiagnosticScope {
      .init(
        generation: generation, epoch: epoch, nativeEpoch: nativeEpoch,
        videoRevision: videoRevision, routeRevision: outputRouteRevision)
    }
    private var videoDiagnosticEligibility: PlaybackVideoDiagnosticEligibility {
      switch state {
      case .idle: return .idle
      case .preparing: return .preparing
      case .ready: return .startup
      case .paused: return .paused
      case .buffering: return .buffering
      case .ended, .failed: return .ended
      case .playing: break
      }
      if seeking != nil || completingSeek != nil { return .seeking }
      if outputRecovering { return .recovering }
      if holdingFrozen { return .frozen }
      if normalActivity != .active { return .inactiveOutput }
      if !hasVideoOutput { return .videoUnavailable }
      if !anchored || startup != .running { return .startup }
      if intent.rate <= 0 { return .zeroRate }
      if videoSupply.phase == .drained { return .ended }
      return .eligible
    }
    func videoDiagnosticTick(at now: UInt64, force: Bool = false) {
      let scope = videoDiagnosticScope
      guard videoDiagnosticState.closedScope != scope else { return }
      if !force, !videoDiagnosticState.manual, videoDiagnosticState.sampledScope == scope,
        let last = videoDiagnosticState.sampledAt,
        now >= last, now - last < 1_000_000_000
      {
        return
      }
      var value = PlaybackVideoDiagnosticSample(uptimeNanoseconds: now)
      value.scope = scope
      value.eligibility = videoDiagnosticEligibility
      value.state = state
      value.requestedRate = playbackRate
      value.effectiveRate = intent.rate
      value.normalActivity = String(describing: normalActivity)
      value.audioSamples = UInt64(deliveredAudioSamples)
      value.audioSubmittedEnd = diagnosticSeconds(audioSupply.submittedEnd)
      value.acceptedVideo = UInt64(deliveredVideoFrames)
      value.droppedVideo = UInt64(droppedVideoFrames)
      value.pending = pending.diagnosticSnapshot()
      value.admission = run?.worker.events.admission.diagnosticSnapshot()
      value.retainedOutputBytes = history.bytes
      if let media = pending.first(.video) {
        value.pendingVideoEnd = diagnosticSeconds(
          CMTimeAdd(
            CMSampleBufferGetPresentationTimeStamp(media.sample),
            CMSampleBufferGetDuration(media.sample)))
      } else {
        value.pendingVideoEnd = videoDiagnosticState.discardedEnd
      }
      if let receipt = normalVideoReceipt, receipt.generation == generation,
        receipt.epoch == epoch, receipt.videoRevision == videoRevision,
        receipt.route == outputRouteRevision
      {
        value.lastAcceptedPTS = diagnosticSeconds(receipt.pts)
        value.lastAcceptedEnd = diagnosticSeconds(receipt.end)
      }
      if let worker = run?.worker.diagnosticSnapshot,
        worker.generation == generation, worker.nativeEpoch == nativeEpoch
      {
        value.worker = worker
      }
      value.workerProgressReceivedAt = videoDiagnosticState.progressReceivedAt
      if let output = output.diagnosticMailbox.load(), output.epoch == epoch,
        output.videoRevision == videoRevision
      {
        value.output = output
        value.clockSeconds = output.clockSeconds
        value.clockObservedAt = output.observedAt
        if videoDiagnosticState.displayedScope == scope {
          value.output?.displayedPTS = videoDiagnosticState.displayedPTS
          value.output?.displayedSampleSerial = videoDiagnosticState.displayedSerial
          value.output?.displayUnavailable =
            videoDiagnosticState.displayedPTS == nil
            ? "runningObservationUnavailable" : nil
        }
      }
      if let operation = videoDiagnosticState.operation, operation.scope == scope {
        value.outputOperationStartedAt = operation.startedAt
      }
      value.input = source?.diagnosticSnapshot()
      value.input?.playbackReader = source?.liveReaderState
      if let dvr = dvrSession?.diagnosticMailbox.load() {
        value.input?.dvrLifecycle = dvr.dvrLifecycle
        value.input?.captureActive = dvr.captureActive
        value.input?.receptionRevision = dvr.receptionRevision
      }
      videoDiagnosticState.sample(value)
    }
    private func finishVideoDiagnostics(_ boundary: VideoDiagnosticBoundary) {
      let scope = videoDiagnosticScope
      guard videoDiagnosticState.closedScope != scope else { return }
      guard state != .idle || !videoDiagnosticState.recorder.history.isEmpty else { return }
      let now = diagnosticUptime()
      if videoDiagnosticState.sampledAt.map({ now >= $0 }) ?? true {
        videoDiagnosticTick(at: now, force: true)
      }
      videoDiagnosticState.finish(boundary, at: now, scope: scope)
    }
    private func reconcileVideoDiagnostics() {
      if state == .idle || state == .failed || state == .ended {
        videoDiagnosticState.task?.cancel()
        videoDiagnosticState.task = nil
        return
      }
      guard !videoDiagnosticState.manual, videoDiagnosticState.task == nil else { return }
      videoDiagnosticState.task = Task { [weak self] in
        while !Task.isCancelled {
          do { try await Task.sleep(for: .seconds(1)) } catch { break }
          guard !Task.isCancelled else { break }
          await self?.videoDiagnosticTick(at: diagnosticUptime())
        }
      }
    }
    private func beginDiagnosticOutputOperation() -> UInt64 {
      videoDiagnosticState.operationSerial &+= 1
      let id = videoDiagnosticState.operationSerial
      videoDiagnosticState.operation = (id, diagnosticUptime(), videoDiagnosticScope)
      return id
    }
    private func endDiagnosticOutputOperation(_ id: UInt64) {
      if videoDiagnosticState.operation?.id == id { videoDiagnosticState.operation = nil }
    }
  #endif
  struct CaptionClockRequest: Sendable {
    let position: PlaybackTime
    let scope: CaptionScope
    let nativeEpoch: UInt64?
    let videoRevision: UInt64
    let video: CaptionVideoGeometry?

    init(
      position: PlaybackTime, source: PlaybackSourceID?, scope: CaptionScope,
      nativeEpoch: UInt64?, videoRevision: UInt64, history: MediaEvidenceHistory
    ) {
      self.position = position
      self.scope = scope
      self.nativeEpoch = nativeEpoch
      self.videoRevision = videoRevision
      if let source, let nativeEpoch {
        video =
          history.captionVideo(
            at: position.cmTime, source: source, generation: scope.generation,
            nativeEpoch: nativeEpoch, videoRevision: videoRevision)?.geometry
      } else {
        video = nil
      }
    }

    func matches(
      scope: CaptionScope, epoch: UInt64, nativeEpoch: UInt64?, videoRevision: UInt64
    ) -> Bool {
      self.scope == scope && position.epoch == epoch && self.nativeEpoch == nativeEpoch
        && self.videoRevision == videoRevision
    }

    /// Whether this request still answers for `position`, less than `limit` after its own.
    func covers(
      _ position: PlaybackTime, within limit: Duration, scope: CaptionScope,
      nativeEpoch: UInt64?, videoRevision: UInt64
    ) -> Bool {
      guard
        matches(
          scope: scope, epoch: position.epoch, nativeEpoch: nativeEpoch,
          videoRevision: videoRevision)
      else { return false }
      let elapsed = CMTimeSubtract(position.cmTime, self.position.cmTime)
      return elapsed.isNumeric && CMTimeCompare(elapsed, .zero) >= 0
        && Duration.seconds(elapsed.seconds) < limit
    }
  }

  private struct Run: Sendable {
    let worker: any MediaWorking
    let generation: UInt64
  }
  private var positionTracker = PlaybackPositionTracker()
  private var positionClock = PlaybackTime.invalid
  private struct PositionEvidenceQuery {
    let clock: PlaybackTime
    let kind: PlaybackTrack.Kind?
    let stamp: MediaSourceStamp?
  }
  private func publishPosition(
    _ publication: NativeInformationPublication? = nil, sampleOverride: MediaSourceStamp? = nil,
    notify: Bool = true, immediate: Bool = false
  ) {
    let p = publication ?? receivedInformation
    let kind: PlaybackTrack.Kind? =
      hasVideoOutput ? .video : audioAccepted ? .audio : state == .ended ? enabledSeekKind : nil
    let scope = PositionScope(
      source: source?.sourceID ?? catalog?.sourceID, generation: generation,
      epoch: epoch, nativeEpoch: nativeEpoch ?? 0,
      trackRevision: kind == .video ? videoRevision : audioRevision, kind: kind)
    let query = PositionEvidenceQuery(
      clock: positionClock, kind: kind,
      stamp: kind.flatMap { evidence.sourceStamp(at: positionClock.cmTime, kind: $0) })
    let info = currentRecordingSeekInformation
    let approximate = ApproximateSeekPlanner.availability(
      state: state, seekInFlight: seeking != nil,
      capabilities: info?.capabilities ?? catalog?.capabilities,
      context: { recordingSeekContext(information: info, reusing: query) })
    let before = positionTracker.current
    let value = positionTracker.update(
      clock: anchored ? positionClock : .invalid, sample: sampleOverride ?? query.stamp,
      origin: p?.recordingStart ?? source?.recordingStart ?? .unobserved,
      capabilities: p?.capabilities ?? catalog?.capabilities, scope: scope, state: state,
      elapsedSeek: approximate, recordingCacheByteRange: source?.recordingCacheByteRange)
    if value.revision != before.revision,
      notify || value.recordingCacheByteRange != before.recordingCacheByteRange
    {
      informationProgressChanged(value, immediate: immediate)
    }
  }
  public func position() async -> PlaybackPositionSnapshot {
    let token = generation
    let clock = await output.currentTime
    if token == generation { positionClock = PlaybackTime(clock, epoch: epoch) }
    publishPosition(informationPublication(), notify: false)
    return positionTracker.current
  }
  private var decodedSeekStart: MediaSourceStamp?
  private struct Seeking {
    let requested: PlaybackTime
    var resume: Bool
    let range: SeekTimeRange?
    let hasVideo: Bool
    var completion: CheckedContinuation<SeekResult, Error>?
  }
  private enum LivePhase { case connected, suspended, reconnecting, failed }
  private enum CommandIntent { case stopped, paused, playing }
  private enum OperationPresentation { case clear, preserveFrozen }
  private var livePhase: LivePhase?
  private var commandIntent = CommandIntent.stopped
  private var livePause: (id: UUID, task: Task<Void, Never>)?
  private var liveReconnect: (id: UUID, task: Task<Void, Error>)?
  private var presentationFreeze: Task<Void, Never>?
  private var holdingFrozen = false {
    didSet {
      if !holdingFrozen {
        history.reserveFrozenVideo(bytes: 0)
        frozenInformation = nil
        frozenService = nil
        frozenProgram = nil
        captionResults.removeAll()
      }
    }
  }
  private let informationExecutor = InformationExecutor()
  var positionPublication = PositionPublication()
  var informationObservations = InformationObservationState()
  var informationReconciliation: Task<Void, Never>?
  var informationInvalidationConsumer: Task<Void, Never>?
  var informationLastSignature: InformationObservationSignature?
  var informationDirty = false
  var informationPresentationGate = PresentationInformationGate()
  var informationPresentationRetry: Task<Void, Never>?
  var informationJob: UUID?
  var observationExecutor: InformationExecutor { informationExecutor }
  var observationPosition: PlaybackPositionSnapshot { positionTracker.current }
  var observationCurrentCaption: AppliedCaptionSnapshot {
    (captionPresentation.appliedCaption
      ?? AppliedCaptionSnapshot(scope: captionScope, sequence: 0, image: nil, position: nil))
      .activity(outputActivity())
  }
  func observationSignature() -> InformationObservationSignature {
    let p = informationPublication()
    let contentRevision: UInt64
    if informationObservations.interests.contains(.captionContent) {
      if livePhase == .suspended, let frozen = pausedCaptionContent {
        contentRevision = frozen.observationRevision(
          settings: captionSettings, revisions: captionSelectionRevisions)
      } else {
        contentRevision = CaptionContentProjector.observationRevision(
          timeline: captions, catalog: catalog,
          at: positionClock, settings: captionSettings, revisions: captionSelectionRevisions,
          expectedNativeEpoch: nativeEpoch)
      }
    } else {
      contentRevision = 0
    }
    return .init(
      scope: .init(
        sourceID: source?.sourceID ?? catalog?.sourceID,
        generation: generation, epoch: epoch,
        acquisitionEpoch: p?.stamp.observation?.acquisitionEpoch ?? catalog?.observation
          .acquisitionEpoch ?? 0),
      state: state, input: p?.capabilities?.revision ?? catalog?.capabilities.revision ?? 0,
      tracks: informationTrackRevision, content: p?.summary.typed_content_revision ?? 0,
      acquisition: p?.summary.state_revision ?? 0, clock: p?.summary.clock_mapping_revision ?? 0,
      history: p?.summary.program_history_revision ?? 0,
      caption: informationExecutor.invalidations.revision &+ contentRevision,
      displayed: notifiedPresentation,
      materialization: (p?.si != nil ? 1 : 0) | (p?.clock != nil ? 2 : 0))
  }
  func requestObservationInformationRetry() {
    let interests = informationObservations.interests
    guard
      interests.contains(.services) || interests.contains(.tracks)
        || interests.contains(.presentedProgram)
    else { return }
    let publication = informationPublication()
    if publication?.si == nil
      || (interests.contains(.presentedProgram) && publication?.clock == nil)
    {
      run?.worker.requestInformationRetry()
    }
  }
  func observationInputs() -> InformationObservationInputs {
    .init(
      signature: observationSignature(), publication: informationPublication(),
      input: currentInputInformation(), tracks: currentTrackInformation(),
      service: catalog?.serviceID,
      frozenPublication: frozenInformation, frozenService: frozenService,
      frozenProgram: frozenProgram)
  }
  func observationPiPCaption() async -> (caption: AppliedCaptionSnapshot, frozen: Bool) {
    let receipt = await pipBranch.captionReceipt(scope: pipCaptionScope)
    let caption =
      if let caption = receipt.caption { caption } else {
        await captionCoordinator.information(output: .pictureInPicture, scope: pipCaptionScope)
      }
    return (caption.activity(outputActivity(output: .pictureInPicture)), receipt.frozen)
  }
  func observationPresentation() async -> (PresentationSnapshot, NativeClockProof?) {
    await presentedReceipt()
  }
  var observationNormalCaptionFrozen: Bool { normalActivity == .active && holdingFrozen }

  private let broadcastExecutor = BroadcastExecutor()
  private let broadcastEventCoordinator = BroadcastEventCoordinator()
  public func broadcastEvents() async throws -> BroadcastEventSubscription {
    guard broadcastRequest.information.contains(.events) else {
      throw BroadcastAccessError.disabled
    }
    return try await broadcastEventCoordinator.subscribe(broadcastControl, epoch: epoch) {
      [weak self] in
      await self?.broadcastPresentationClock()
    }
  }
  private func broadcastPresentationClock() async -> BroadcastPresentationClock? {
    let token = generation
    let (receipt, proof) = await presentedReceipt()
    let p = informationPublication()
    guard let identity = receipt.identity, let proof, let p, let si = p.si, let clock = p.clock,
      let service = catalog?.serviceID, token == generation
    else { return nil }
    let position = receipt.position ?? identity.pts
    var time = position.native
    time.epoch = identity.nativeEpoch
    let view = await broadcastExecutor.presentationClock(
      proof: proof, si: si, clock: clock, service: service, identity: identity, time: time)
    guard token == generation, let view, view.valid else { return nil }
    return BroadcastPresentationClock(
      observation: AcquisitionIdentity(view.observation), presentationEpoch: epoch,
      service: service, position: position, sourceOffset: view.source_offset,
      recordingPosition: PlaybackTime(view.recording_position), stc90kHz: view.stc_90khz,
      utcLower: PlaybackTime(view.utc_lower), utcUpper: PlaybackTime(view.utc_upper),
      paused: receipt.frozen || state != .playing && state != .buffering,
      recordingStart: RecordingStartInformation(view.recording_start),
      programStartUTC: PlaybackTime(view.program_start_utc),
      intervalFirstPCROffset: view.interval_first_pcr_offset)
  }
  private var mmtApplication: MMTApplicationPresentationObservation?

  /// Observes application state at the actual presented position of the selected MMT service.
  /// A new observation retires the previous one. DVR playback is unsupported.
  public func observeMMTApplicationPresentation(limits: MMTApplicationPresentationLimits = .init())
    async throws -> MMTApplicationPresentationObservation
  {
    if source?.isDVR == true { throw MMTApplicationDataError.unsupported }
    guard let source, !source.isDVR,
      !source.isLive || livePhase == .connected && livePause == nil,
      let run, run.generation == generation,
      state == .preparing || state == .ready || state == .playing || state == .buffering
    else { throw MMTApplicationDataError.notActive }
    if catalog?.mmtService == false { throw MMTApplicationDataError.unsupported }
    try Task.checkCancellation()
    let id = UUID()
    let observation = try MMTApplicationPresentationObservation(
      id: id, epoch: epoch, limits: limits, recording: !source.isLive,
      clock: { [weak self] final in await self?.mmtApplicationClock(id: id, final: final) },
      onCancel: { [weak self] in await self?.retireMMTApplication(id: id) })
    mmtApplication?.finish()
    mmtApplication = observation
    run.worker.configureMMTApplication(observation.reception)
    return observation
  }

  private func mmtApplicationClock(id: UUID, final: Bool) async -> MMTApplicationPresentationClock?
  {
    let token = generation
    let (receipt, presentedProof) = await presentedReceipt()
    guard mmtApplication?.id == id, token == generation,
      let clock = informationPublication()?.clock, let service = catalog?.serviceID
    else { return nil }
    var identity = receipt.identity
    var proof = presentedProof
    // The ended transition follows output drain. Audio has no sample covering its
    // exclusive end; retain the last submitted sample's own proof for that boundary.
    if final, identity == nil,
      let media = history.samples.last(where: {
        $0.workerGeneration == generation && $0.clockProof != nil
      })
    {
      identity = .init(
        scope: .init(sourceID: service.sourceID, generation: generation, epoch: epoch),
        nativeEpoch: media.nativeEpoch, sampleID: media.sampleID, trackID: media.trackID,
        pts: PlaybackTime(CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: epoch),
        duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: epoch))
      proof = media.clockProof
    }
    guard let identity, let proof else { return nil }
    var position = receipt.position ?? identity.pts
    if final, identity.duration.valid, identity.duration.value > 0 {
      let end = CMTimeAdd(identity.pts.cmTime, identity.duration.cmTime)
      position = PlaybackTime(
        CMTimeMaximum(
          identity.pts.cmTime,
          CMTimeSubtract(end, CMTime(value: 1, timescale: 1_000_000))), epoch: epoch)
    }
    var time = position.native
    time.epoch = identity.nativeEpoch
    return .init(
      proof: proof, correlation: clock, service: service, identity: identity, time: time,
      paused: receipt.frozen || state != .playing && state != .buffering)
  }

  private func retireMMTApplication(id: UUID? = nil) {
    guard let observation = mmtApplication, id == nil || observation.id == id else { return }
    observation.finish()
    mmtApplication = nil
    run?.worker.configureMMTApplication(nil)
  }

  private let broadcastControl = BroadcastControl()
  private var broadcastRequest = BroadcastRequest.disabled
  public func setBroadcastRequest(_ request: BroadcastRequest) async {
    let begin = DispatchTime.now().uptimeNanoseconds
    defer { broadcastExecutor.work.coordinated(DispatchTime.now().uptimeNanoseconds - begin) }
    guard request != broadcastRequest else { return }
    broadcastRequest = request
    if let run {
      run.worker.configureBroadcast(broadcastControl.begin(request))
    } else {
      broadcastControl.disable()
    }
  }
  public func broadcastStatistics() async throws -> BroadcastWorkStatistics {
    try await broadcastExecutor.statistics(broadcastControl)
  }
  public func broadcastSnapshot() async throws -> BroadcastSnapshot {
    let begin = DispatchTime.now().uptimeNanoseconds
    let token = generation
    broadcastExecutor.work.coordinated(DispatchTime.now().uptimeNanoseconds - begin)
    let value = try await broadcastExecutor.snapshot(broadcastControl)
    let finished = DispatchTime.now().uptimeNanoseconds
    defer {
      broadcastExecutor.work.coordinated(DispatchTime.now().uptimeNanoseconds - finished)
    }
    guard token == generation else { throw BroadcastAccessError.stale }
    return value
  }
  /// Yields when a new broadcast snapshot is published or the request changes. A consumer
  /// reads ``broadcastSnapshot()`` after each update instead of polling it.
  public func broadcastUpdates() throws -> AsyncStream<Void> { try broadcastControl.updates() }
  public func broadcastChanges(after cursor: BroadcastCursor) async throws -> BroadcastDelta {
    let token = generation
    let value = try await broadcastExecutor.changes(broadcastControl, after: cursor)
    guard token == generation else { throw BroadcastAccessError.stale }
    return value
  }
  public func module(_ key: BroadcastModuleKey, timeout: Duration = .seconds(5)) async throws
    -> BroadcastModuleSnapshot
  {
    let token = generation
    let value = try await broadcastExecutor.module(broadcastControl, key: key, timeout: timeout)
    guard token == generation else { throw BroadcastAccessError.stale }
    return value
  }
  private var notifiedPresentation: PlaybackTime?
  private var informationPresentationRevision: UInt64 = 0
  private var informationTrackRevision: UInt64 = 0
  private var receivedInformation: NativeInformationPublication?
  private var frozenInformation: NativeInformationPublication?
  private var frozenService: PlaybackServiceID?
  private var frozenProgram: PresentedProgramInformation?
  private func informationPublication() -> NativeInformationPublication? {
    if run == nil, livePhase == .suspended { return receivedInformation }
    guard let p = run?.worker.information?.latest(), p.generation == generation else {
      return nil
    }
    let publicationSource = p.stamp.observation?.source ?? p.format.sourceID
    if let catalog {
      guard publicationSource == catalog.sourceID else { return nil }
    } else {
      guard publicationSource == source?.sourceID else { return nil }
    }
    if let origin = p.origin {
      _ = source?.adoptRecordingOrigin(
        origin, timeline: p.mmtTimelineOrigin, connection: p.connection)
    }
    receivedInformation = p
    return p
  }
  private func publishInformationNotice() {
    let p = informationPublication()
    publishPosition(p)
    informationChanged()
  }
  public func inputInformation() async -> InputInformationSnapshot { currentInputInformation() }
  public func transportCapabilities() -> TransportCapabilitySnapshot {
    (informationPublication()?.transportCapabilities ?? .init()).observing(
      videoDecode: observedVideoDecode)
  }
  private func currentInputInformation() -> InputInformationSnapshot {
    let p = informationPublication()
    return InputInformationSnapshot(
      stamp: p?.stamp ?? InformationStamp(), state: p == nil ? .unobserved : .available,
      format: p?.format, capabilities: p?.capabilities ?? catalog?.capabilities,
      recordingTime: p?.capabilities?.recordingTime ?? p?.time,
      recordingStart: p?.recordingStart ?? source?.recordingStart ?? .unobserved,
      selection: ServiceSelectionInformation(p?.summary.selection ?? .init()))
  }
  public func trackInformation() async -> TrackInformationSnapshot { currentTrackInformation() }

  /// Returns the current worker's last observed statistics without reading or decoding input.
  public func playbackStatistics() -> PlaybackStatistics {
    let empty = PlaybackStatistics(
      sourceID: source?.sourceID, generation: generation, epoch: epoch, nativeEpoch: nativeEpoch,
      decodedAudio: nil, decodedVideo: nil, videoProcessing: nil, trackBitrates: [])
    guard let catalog, let stats = run?.worker.playbackStatistics,
      stats.generation == generation, stats.nativeEpoch == nativeEpoch,
      stats.serviceID == catalog.serviceID, stats.observation == catalog.observation,
      stats.catalogRevision == catalog.revision, catalog.sourceID == source?.sourceID
    else { return empty }

    let decodedAudio =
      stats.audioRevision == audioRevision && audioSelectionSnapshot.availability == .available
        && stats.decodedAudio?.trackID == audioSelectionSnapshot.appliedTrack
      ? stats.decodedAudio : nil
    let decodedVideo =
      stats.videoRevision == videoRevision && videoSelectionSnapshot.availability == .available
        && stats.decodedVideo?.trackID == videoSelectionSnapshot.appliedTrack
      ? stats.decodedVideo : nil
    let tracks = Set(catalog.tracks.map(\.id))
    let trackBitrates = stats.trackBitrates.filter { rate in
      rate.serviceID == catalog.serviceID && rate.observation == catalog.observation
        && rate.intervalEnd.epoch == nativeEpoch
        && tracks.contains(rate.trackID)
    }
    return PlaybackStatistics(
      sourceID: catalog.sourceID, generation: generation, epoch: epoch, nativeEpoch: nativeEpoch,
      decodedAudio: decodedAudio, decodedVideo: decodedVideo,
      videoProcessing: decodedVideo == nil ? nil : stats.videoProcessing,
      trackBitrates: trackBitrates)
  }
  private func currentTrackInformation() -> TrackInformationSnapshot {
    let availability: InformationState =
      catalog != nil
      ? .available
      : informationPublication()?.format.outer == .tlv ? .unsupported : .unobserved
    return TrackInformationSnapshot(
      observation: catalog?.observation ?? informationPublication()?.stamp.observation,
      revision: informationTrackRevision,
      tracks: catalog?.tracks ?? [], audioSelection: audioSelectionSnapshot,
      videoSelection: videoSelectionSnapshot, state: availability
    )
  }
  public func serviceInformation() async -> ServiceInformationSnapshot {
    let token = generation
    let p = informationPublication()
    if p?.si == nil { run?.worker.requestInformation() }
    let result = await informationExecutor.services(p)
    guard token == generation else {
      return ServiceInformationSnapshot(state: .stale, programState: .stale)
    }
    return result
  }
  public func mmtEvidence() async -> MMTEvidenceSnapshot {
    let token = generation
    let publication = informationPublication()
    if publication?.si == nil { run?.worker.requestInformation() }
    let result = await informationExecutor.mmtEvidence(publication)
    guard token == generation else { return .init(state: .stale) }
    return result
  }
  private func presentedReceipt() async -> (PresentationSnapshot, NativeClockProof?) {
    let receiptGeneration = generation
    if normalActivity != .active {
      let token = generation
      let timeline = epoch
      let observation = await pipBranch.observation()
      guard token == generation, timeline == epoch, pipActualActive,
        case .available(let video) = observation,
        video.identity.scope.sourceID == source?.sourceID
      else {
        return (
          .init(identity: nil, frozen: false, caption: nil, unavailable: .noDisplayedVideo), nil
        )
      }
      let receipt = await pipBranch.captionReceipt(scope: pipCaptionScope)
      guard token == generation, timeline == epoch, pipActualActive,
        receipt.frozen
          || (video.identity.scope.generation == generation && video.identity.scope.epoch == epoch)
      else {
        return (
          .init(identity: nil, frozen: false, caption: nil, unavailable: .unknownSurface), nil
        )
      }
      let caption =
        if let applied = receipt.caption { applied } else {
          await captionCoordinator.information(output: .pictureInPicture, scope: pipCaptionScope)
        }
      let proof = await pipBranch.clockProof(for: video.identity)
      guard token == generation, timeline == epoch, pipActualActive else {
        return (
          .init(identity: nil, frozen: false, caption: nil, unavailable: .unknownSurface), nil
        )
      }
      return (
        .init(
          identity: video.identity, frozen: receipt.frozen, caption: caption,
          unavailable: nil), proof ?? evidence.proof(for: video.identity)
      )
    }
    if holdingFrozen, let video = await output.frozenVideo {
      guard receiptGeneration == generation, holdingFrozen else {
        return (
          PresentationSnapshot(
            identity: nil, frozen: false, caption: nil, unavailable: .unknownSurface),
          nil
        )
      }
      switch video.presentation {
      case .available(let v):
        return (
          PresentationSnapshot(
            identity: v.identity, frozen: true, caption: v.caption, unavailable: nil),
          video.proof
        )
      case .unavailable(let r):
        return (
          PresentationSnapshot(
            identity: video.identity, frozen: true, caption: nil, unavailable: r),
          video.proof
        )
      }
    }
    let token = generation
    let pe = epoch
    let route = outputRouteRevision
    let observed = await output.observePresentation(
      output: .normal, reusingDisplayedFor: steadyPlayback ? limits.steadyDisplayedReuse : .zero)
    guard token == generation, pe == epoch, route == outputRouteRevision, normalActivity == .active
    else {
      return (
        PresentationSnapshot(
          identity: nil, frozen: false, caption: nil, unavailable: .unknownSurface), nil
      )
    }
    let media: OwnedMedia?
    var receiptPosition: PlaybackTime?
    if let surface = observed.surfaceID, observed.videoWasDisplayed {
      media = OutputHistory.uniqueVideo(in: history.samples, on: surface)
    } else if videoSelectionSnapshot.appliedTrack == nil {
      let time = await output.currentTime
      guard token == generation, pe == epoch else {
        return (
          PresentationSnapshot(
            identity: nil, frozen: false, caption: nil, unavailable: .unknownSurface),
          nil
        )
      }
      receiptPosition = PlaybackTime(time, epoch: epoch)
      media = history.samples.first { m in
        let start = CMSampleBufferGetPresentationTimeStamp(m.sample)
        let end = CMTimeAdd(start, CMSampleBufferGetDuration(m.sample))
        return m.kind == .audio && time.isNumeric && CMTimeCompare(start, time) <= 0
          && CMTimeCompare(time, end) < 0
      }
    } else {
      media = nil
    }
    guard let media, let catalog else {
      return (
        PresentationSnapshot(
          identity: nil, frozen: false, caption: nil, unavailable: .noDisplayedVideo), nil
      )
    }
    if media.kind == .video && media.workerGeneration != generation {
      return (
        PresentationSnapshot(
          identity: nil, frozen: false, caption: nil,
          unavailable: .unknownSurface), nil
      )
    }
    let id = PresentationIdentity(
      scope: PresentationScope(
        sourceID: catalog.sourceID, generation: generation, epoch: epoch),
      nativeEpoch: media.nativeEpoch, sampleID: media.sampleID, trackID: media.trackID,
      pts: PlaybackTime(CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: epoch))
    let caption = captionPresentation.appliedCaption
    return (
      PresentationSnapshot(
        identity: id, frozen: false,
        caption: caption?.scope.generation == generation ? caption : nil, unavailable: nil,
        position: receiptPosition),
      media.clockProof
    )
  }
  func observeDisplayedVideo(output outputID: CaptionOutputID) async -> DisplayObservationResult {
    if outputID == .pictureInPicture { return await pipBranch.observation() }
    guard normalActivity == .active else { return .unavailable(.noDisplayedVideo) }
    guard let catalog else {
      return .unavailable(.noDisplayedVideo)
    }
    let scope = PresentationScope(
      sourceID: catalog.sourceID, generation: generation, epoch: epoch)
    let route = outputRouteRevision
    let observed = await output.observePresentation(output: .normal)
    guard normalActivity == .active, route == outputRouteRevision, scope.generation == generation,
      scope.epoch == epoch,
      self.catalog?.sourceID == scope.sourceID
    else { return .unavailable(.stale) }
    return DisplayObservation.resolve(
      observed, candidates: history.samples,
      scope: scope, output: outputID)
  }

  public func captureImage(_ request: ImageCaptureRequest = .init()) async throws -> CapturedImage {
    try request.validate()
    if Task.isCancelled { throw ImageCaptureFailure.cancelled }
    let job = try presentationBudget.reserveJob()
    defer { withExtendedLifetime(job) {} }
    let (source, scope, pipRevision) = try await acquireImageSource(request)
    let task = Task.detached { [imageRenderer, captionCoordinator] in
      let captions = try await ImageCapture.redrawCaptions(
        for: source, request: request, coordinator: captionCoordinator)
      return try imageRenderer(source, request, captions)
    }
    let result = await withTaskCancellationHandler(
      operation: { await task.result },
      onCancel: { task.cancel() })
    try await checkImageCapture(scope, pipRevision: pipRevision)
    return try result.get()
  }
  public func presentationResourceUsage() async -> PresentationResourceUsage {
    let pip = await pipBranch.usage
    let usage = presentationBudget.usage
    return PresentationResourceUsage(
      imageJobs: usage.jobs, imageOwners: usage.owners,
      imageBytes: usage.bytes, peakImageBytes: usage.peakBytes,
      pipPending: pip.pending, pipInFlight: pip.running, pipBytes: pip.yuvBytes,
      peakPiPBytes: pip.peakYUVBytes,
      pipGPUBytes: pip.gpuBytes, peakPiPGPUBytes: pip.peakGPUBytes,
      pipDroppedFrames: UInt64(pip.dropped))
  }

  private struct ImageCaptureScope: Equatable {
    let incarnation, operation, generation, epoch, route, videoRevision: UInt64
    let videoRequest: UInt64
    let nativeEpoch: UInt64?
    let output: CaptionOutputID?
    let frozen: Bool
  }

  private var imageCaptureScope: ImageCaptureScope {
    let activeOutput: CaptionOutputID? =
      if normalActivity == .active { .normal } else if pipActualActive && pipEnabled {
        .pictureInPicture
      } else { nil }
    return ImageCaptureScope(
      incarnation: sourceIncarnation, operation: userOperationRevision,
      generation: generation, epoch: epoch, route: outputRouteRevision,
      videoRevision: videoRevision, videoRequest: videoIntent.revision,
      nativeEpoch: nativeEpoch, output: activeOutput,
      frozen: activeOutput == .normal && holdingFrozen)
  }

  private func checkImageCapture(_ scope: ImageCaptureScope, pipRevision: UInt64?) async throws {
    let pipCurrent =
      if let pipRevision { await pipBranch.captureRevision == pipRevision } else { true }
    if Task.isCancelled { throw ImageCaptureFailure.cancelled }
    guard pipCurrent, imageCaptureScope == scope, state != .idle, state != .failed else {
      throw ImageCaptureFailure.stale
    }
  }

  func acquireImageSource(includeCaptions: Bool) async throws -> DisplayImageSource {
    try await acquireImageSource(
      .init(includeCaptions: includeCaptions, framePolicy: .displayedOnly)
    ).0
  }

  private func acquireImageSource(_ request: ImageCaptureRequest) async throws
    -> (DisplayImageSource, ImageCaptureScope, UInt64?)
  {
    guard source != nil, state != .idle, state != .failed else {
      throw ImageCaptureFailure.unavailable(.noDisplayedVideo)
    }
    let incarnation = sourceIncarnation
    let operation = userOperationRevision
    let videoRequest = videoIntent.revision
    let requiresMatchedCaptions = request.framePolicy == .displayedOnly && request.includeCaptions
    let deadline = ContinuousClock.now + .seconds(2)
    var unavailable = ImageCaptureUnavailable.noDisplayedVideo
    while true {
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      guard incarnation == sourceIncarnation, operation == userOperationRevision,
        videoRequest == videoIntent.revision,
        state != .idle, state != .failed
      else { throw ImageCaptureFailure.stale }
      let expired = ContinuousClock.now >= deadline
      let scope = imageCaptureScope
      let before =
        request.includeCaptions && scope.output == .normal
        ? captionPresentation.captureSnapshot() : nil
      var observation: (ImageCaptureCandidate, UInt64?)?
      do {
        observation = try await imageObservation(request, scope: scope, captions: before)
      } catch ImageCaptureFailure.unavailable(let reason) {
        unavailable = reason
      } catch ImageCaptureFailure.stale {
        unavailable = .outputUnavailable
      }
      if let (candidate, pipRevision) = observation, scope == imageCaptureScope {
        if requiresMatchedCaptions, case .unavailable(let reason) = candidate.captionStatus {
          unavailable = reason
        } else {
          let source = try await candidate.copy(budget: presentationBudget)
          try await checkImageCapture(scope, pipRevision: pipRevision)
          if requiresMatchedCaptions, let before,
            !captionPresentation.captureSnapshot().matches(before)
          {
            unavailable = .captionApplying
          } else {
            return (source, scope, pipRevision)
          }
        }
      }
      guard incarnation == sourceIncarnation, operation == userOperationRevision,
        videoRequest == videoIntent.revision,
        state != .idle, state != .failed
      else { throw ImageCaptureFailure.stale }
      if expired { throw ImageCaptureFailure.unavailable(unavailable) }
      do {
        try await Task.sleep(until: min(deadline, .now + .milliseconds(16)))
      } catch { throw ImageCaptureFailure.cancelled }
    }
  }

  private func imageObservation(
    _ request: ImageCaptureRequest, scope: ImageCaptureScope,
    captions before: CaptionPresentationMailbox.CaptureSnapshot?
  )
    async throws -> (ImageCaptureCandidate, UInt64?)
  {
    guard seeking == nil, completingSeek == nil else {
      throw ImageCaptureFailure.unavailable(.noDisplayedVideo)
    }
    guard let activeOutput = scope.output else {
      throw ImageCaptureFailure.unavailable(.outputUnavailable)
    }
    guard let source else { throw ImageCaptureFailure.unavailable(.noDisplayedVideo) }
    let timeline = PresentationScope(
      sourceID: source.sourceID, generation: scope.generation, epoch: scope.epoch)
    let track = videoSelectionSnapshot.appliedTrack
    if activeOutput == .pictureInPicture {
      let (candidate, revision) = try await pipBranch.capture(
        request, scope: timeline,
        nativeEpoch: scope.nativeEpoch, track: track, selection: scope.videoRevision)
      return (candidate, revision)
    }
    if scope.frozen, let frozen = await output.frozenVideo,
      frozen.identity.scope.sourceID == timeline.sourceID,
      let pixel = CMSampleBufferGetImageBuffer(frozen.sample)
    {
      let stamp = VideoObservationStamp(
        revision: scope.generation,
        uptimeNanoseconds: DispatchTime.now().uptimeNanoseconds)
      var candidate = ImageCaptureCandidate(
        video: ObservedVideo(
          pixelBuffer: pixel, sample: frozen.sample,
          identity: frozen.identity, output: .normal, stamp: stamp, evidence: .frozen))
      if let before {
        switch frozen.presentation {
        case .available(let presentation)
        where captionPresentation.captureSnapshot().matches(before):
          candidate.useCaption(presentation.caption, stamp: before.stamp)
        case .unavailable(.captionUnobserved):
          candidate.captionStatus = .unavailable(.captionUnobserved)
        default: candidate.captionStatus = .unavailable(.captionApplying)
        }
      }
      return (candidate, nil)
    }
    guard let nativeEpoch = scope.nativeEpoch, let track else {
      throw ImageCaptureFailure.unavailable(.noDisplayedVideo)
    }
    let presentation = await output.observePresentation(output: .normal)
    guard imageCaptureScope == scope else { throw ImageCaptureFailure.stale }
    let candidates = history.captureVideo(
      scope: timeline, route: scope.route, nativeEpoch: nativeEpoch,
      track: track, videoRevision: scope.videoRevision)
    let video = try DisplayObservation.capture(
      presentation, candidates: candidates,
      scope: timeline, policy: request.framePolicy)
    var candidate = ImageCaptureCandidate(video: video)
    if let before {
      if !captionPresentation.captureSnapshot().matches(before) {
        candidate.captionStatus = .unavailable(.captionApplying)
      } else if let receipt = before.receipt, receipt.scope == captionScope, let catalog {
        let withoutComponents = Set(
          [CaptionPlane.caption, .superimpose].filter { plane in
            let settings = captionSettings[plane] ?? CaptionSettings()
            return settings.component == .automatic
              && settings.selectedComponent(in: catalog, plane: plane) == nil
          })
        if candidate.canUseInlineCaption(
          receipt, at: presentation.clock, withoutComponents: withoutComponents)
        {
          candidate.useCaption(receipt, stamp: before.stamp, withoutComponents: withoutComponents)
        } else {
          candidate.captionStatus = .unavailable(.captionUnobserved)
        }
      } else {
        candidate.captionStatus = .unavailable(.captionUnobserved)
      }
    }
    return (candidate, nil)
  }

  public func presentationInformation() async -> PresentationSnapshot {
    await presentedReceipt().0
  }
  public func presentedProgramInformation() async -> PresentedProgramInformation {
    if holdingFrozen, normalActivity == .active, let frozenProgram, frozenProgram.reason != .limit {
      return frozenProgram
    }
    let token = generation
    let route = outputRouteRevision
    let (receipt, proof) = await presentedReceipt()
    let p = receipt.frozen ? frozenInformation : informationPublication()
    if !receipt.frozen, p?.si == nil || p?.clock == nil {
      run?.worker.requestInformation()
    }
    let service = receipt.frozen ? frozenService : catalog?.serviceID
    let value = await informationExecutor.project(
      proof, identity: receipt.identity, publication: p, service: service,
      at: receipt.position)
    guard token == generation, route == outputRouteRevision else { return .unknown() }
    if receipt.frozen { frozenProgram = value }
    return value
  }

  public private(set) var state = PlaybackState.idle
  /// The current terminal failure. Cleared when the session leaves the failed state.
  public private(set) var failureReport: PlaybackFailureReport?
  private(set) var generation: UInt64 = 0
  private(set) var recordingSeekRate: RecordingSeekRate?
  private var observedVideoDecode: ObservedVideoDecode?
  private var appliedAudioOutput = AudioOutputMode.direct
  private var reportedUltraHDSoftwareDecode = false
  private var changingOperation = false
  private(set) var epoch: UInt64 = 0 {
    didSet {
      if oldValue != epoch {
        dvrFirstPresented = nil
        broadcastControl.invalidatePresentation()
        if source?.isLive == true, !changingOperation {
          // A new native/output clock scope does not replace this input's
          // service or acquisition. Revalidate presentation, keep reception.
          mmtApplication?.resetPresentation(epoch: epoch, retainingReception: true)
        } else if source?.isLive == false, source?.isDVR == false {
          mmtApplication?.resetPresentation(epoch: epoch)
          if !changingOperation { run?.worker.configureMMTApplication(mmtApplication?.reception) }
        } else {
          retireMMTApplication()
        }
      }
    }
  }
  private(set) var acceptedStaleEvents = 0
  private(set) var deliveredVideoFrames = 0
  private(set) var deliveredAudioSamples = 0
  private(set) var peakPendingBytes = 0
  private(set) var activeWorkers = 0
  private(set) var automaticReconnectCount = 0
  private(set) var outputEventCount = 0
  private(set) var captionRenderCount = 0
  private var nativeMetrics = WorkerMetrics()
  private var nativeVideoOverflows: UInt64 = 0
  private var droppedVideoFrames = 0, expiredAudioBuffers = 0, temporaryAudioMissingEpisodes = 0
  private var peakAudioStagingBytes = 0, peakVideoStagingBytes = 0
  private var diagnosticCount = 0
  private var limitCount = 0
  private var recentDiagnostics = PlaybackDiagnosticLog()
  private var recoveryStates: [PlaybackRecoveryState] = []
  private let presentationBudget = PresentationBudget()
  private let imageRenderer:
    @Sendable (DisplayImageSource, ImageCaptureRequest, ImageCapture.CaptionRaster?) throws ->
      CapturedImage
  private let output: AppleOutput
  private let videoSurface: VideoSurface?
  @MainActor public let captionOverlay: CaptionOverlay
  private lazy var captionContentProjector = CaptionContentProjector(
    limits: limits, budget: captionBudget)
  private var captionContentSession = CaptionContentSession()
  private var captionSelectionRevisions: [CaptionPlane: UInt64] = [:]
  private var pausedCaptionContent: FrozenCaptionContent?
  private var captions: CaptionTimeline?
  public private(set) var captionResolution = CaptionResolution.video
  private var videoImageBudget: VideoImageBudget?
  public private(set) var videoFit = CaptionFit.fit
  nonisolated let captionDisplayRegistration = CaptionDisplayRegistration()
  private(set) var captionDisplayGeometry: CaptionDisplayGeometry?
  private var captionDisplayRevision: UInt64 = 0
  private var resolvedCaptionGeometry = CaptionResolutionAvailability.pending
  private var captionSettings: [CaptionPlane: CaptionSettings] = [:]
  private var captionRevision: UInt64 = 0
  private var normalCaptionGeometryRevision: UInt64 = 0
  private var captionResults: [CaptionPlane: CaptionRenderResult] = [:]
  private var captionClockRequest: CaptionClockRequest? {
    didSet { if captionClockRequest == nil, captionPump == nil { latestCaptionRequest = nil } }
  }
  private var latestCaptionRequest: CaptionClockRequest?
  private var audioRefusedAt: ContinuousClock.Instant?
  private var captionPump: Task<Void, Never>?
  private lazy var captionCoordinator = CaptionCoordinator(
    budget: captionBudget,
    didConfirm: { [invalidations = informationExecutor.invalidations] in invalidations.signal() },
    contentCapacityChanged: { [weak self] in await self?.captionContentCapacityChanged() },
    apply: { [weak self] result in await self?.applyCaption(result) })
  public private(set) var userOperationRevision: UInt64 = 0
  private var audioRoute = AudioRouteCoordinator()
  private var audioRouteGateRevision: UInt64 = 0
  private var currentPCMLayout = TrackAudioMetadata.Layout.unknown
  public private(set) var audioSpatializationPolicy = AudioSpatializationPolicy.multichannel
  public func setAudioSpatializationPolicy(_ policy: AudioSpatializationPolicy) async {
    audioSpatializationPolicy = policy
    await output.setAudioSpatializationPolicy(policy)
    emitAudioSessionUpdate()
  }
  func audioDeclarationChanged(_ observer: UUID) {
    guard audioRegistration?.scope.observer == observer else { return }
    emitAudioSessionUpdate()
  }
  private var audioRegistration: AudioSessionRegistration?
  private var audioInterruption = AudioInterruptionCoordinator()
  var audioInterruptionState: AudioInterruptionState { audioInterruption.state }
  private func recordUserOperation() {
    dvrReturnGate?.invalidate()
    dvrReturnGate = nil
    pipRecovery?.task.cancel()
    pipRecovery = nil
    if userOperationRevision < .max { userOperationRevision += 1 }
    audioInterruption.userOperation()
    if let current = dvrReturnProgress, dvrReturnID != nil {
      dvrReturnNotices.publish(
        DVRReturnProgress(
          operationID: current.operationID, mode: current.mode, phase: .cancelled,
          requested: current.requested, current: current.current, edge: current.edge,
          sourceGap: current.sourceGap, effectiveRate: 1,
          failure: .cancelled(operation: .returnToLive, stage: .returnToLive)))
    }
    dvrReturnID = nil
    dvrTemporaryRate = nil
    if case .catchingUp = dvrPlaybackMode { dvrPlaybackMode = .history }
    refreshIntent()
  }
  private func advanceSourceIncarnation() {
    dvrPlaybackMode = .history
    pipRecovery?.task.cancel()
    pipRecovery = nil
    pipBindingGate?.invalidate(.invalidated)
    inlineRestoreOperation = nil
    inlineRestoring = false
    outputRouteRevision &+= 1
    if sourceIncarnation < .max { sourceIncarnation += 1 }
    audioRegistration?.scope.update(source: sourceIncarnation)
    audioRoute.invalidate()
    audioRouteGateRevision += 1
  }
  func registerAudioSession(_ registration: AudioSessionRegistration) async {
    guard registration.scope.isValid else { return }
    audioRegistration?.scope.invalidate()
    if audioRoute.pending != nil { outputRecovering = false }
    audioRoute.invalidate()
    audioRouteGateRevision += 1
    let gateRevision = audioRouteGateRevision
    audioRegistration = registration
    registration.scope.update(source: sourceIncarnation)
    audioInterruption = AudioInterruptionCoordinator()
    audioRoute = AudioRouteCoordinator(snapshot: registration.routeSnapshot())
    refreshIntent()
    await output.setManagedAudioRoutes(true)
    await output.setRouteBlocked(false, revision: gateRevision)
    emitAudioSessionUpdate()
  }
  func unregisterAudioSession(_ observer: UUID) async {
    guard audioRegistration?.scope.observer == observer else { return }
    audioRegistration?.scope.invalidate()
    audioRegistration = nil
    audioInterruption = AudioInterruptionCoordinator()
    audioRoute.invalidate()
    audioRoute = AudioRouteCoordinator()
    audioRouteGateRevision += 1
    await output.setManagedAudioRoutes(false)
    await output.setRouteBlocked(false, revision: audioRouteGateRevision)
    refreshIntent()
  }
  private func emitAudioSessionUpdate() {
    guard let registration = audioRegistration else { return }
    let catalogLayout = catalog?.tracks.first(where: {
      $0.id == audioSelectionSnapshot.appliedTrack
    })?.audio?.layout
    let layout =
      catalogLayout == nil || catalogLayout == .unknown ? currentPCMLayout : catalogLayout!
    registration.emit(
      AudioSessionUpdate(
        state: audioInterruption.state,
        shouldResume: audioInterruption.shouldResume, policy: registration.policy,
        canResume: audioInterruption.canResume && !audioRoute.blocksOutput,
        suppression: audioRoute.accepted ? audioInterruption.suppression : .routeRejected,
        sourceID: catalog?.sourceID ?? source?.sourceID,
        userOperationRevision: userOperationRevision,
        routeRevision: audioRoute.snapshot?.revision ?? 0,
        wasSuspended: audioInterruption.wasSuspended, route: audioRoute.snapshot,
        routeAccepted: !audioRoute.blocksOutput,
        inputLayout: layout,
        multichannelDeclaration: registration.declaration.snapshot,
        spatializationPolicy: audioSpatializationPolicy))
  }
  func handleAudioSessionEvent(_ event: AudioSessionEvent) async {
    guard let registration = audioRegistration,
      registration.scope.observer == event.observer
    else { return }
    switch event.signal {
    case .routeChanged(let route, let reevaluate):
      guard event.sourceIncarnation == sourceIncarnation else { return }
      beginAudioRoute(route, reevaluate: reevaluate, registration: registration)
    case .began(let wasSuspended):
      guard event.sourceIncarnation == sourceIncarnation else { return }
      let wasPlaying =
        commandIntent == .playing
        && (state == .playing || state == .buffering || liveReconnect != nil)
      guard
        let token = audioInterruption.begin(
          source: sourceIncarnation,
          operation: userOperationRevision, wasPlaying: wasPlaying,
          wasSuspended: wasSuspended)
      else { return }
      refreshIntent()
      emitAudioSessionUpdate()
      await applyRate()
      await pausePlayback()
      guard audioRegistration?.scope.observer == event.observer,
        audioInterruption.episode?.token == token
      else { return }
      let finish = audioInterruption.suspended(token)
      emitAudioSessionUpdate()
      if finish { await finishAudioInterruption(token) }
    case .ended(let shouldResume):
      guard
        event.sourceIncarnation == sourceIncarnation
          || event.sourceIncarnation == audioInterruption.episode?.source
      else { return }
      guard audioInterruption.end(shouldResume), let token = audioInterruption.episode?.token
      else { return }
      await finishAudioInterruption(token)
    }
  }
  private func finishAudioInterruption(_ token: UUID) async {
    guard let registration = audioRegistration,
      audioInterruption.episode?.token == token, audioInterruption.state == .resumable
    else { return }
    guard audioRoute.pending == nil else {
      emitAudioSessionUpdate()
      return
    }
    func denial() -> AudioResumeSuppression? {
      audioInterruption.denial(
        policy: registration.policy, source: sourceIncarnation,
        operation: userOperationRevision, playingIntent: commandIntent == .playing,
        routeAccepted: audioRoute.accepted)
    }
    audioInterruption.suppression = denial()
    audioInterruption.canResume = audioInterruption.suppression == nil
    emitAudioSessionUpdate()
    guard audioInterruption.canResume else { return }
    let activated = await registration.prepareForResume()
    guard audioRegistration?.scope.observer == registration.scope.observer,
      audioInterruption.episode?.token == token, audioInterruption.state == .resumable
    else { return }
    audioInterruption.suppression = denial() ?? (activated ? nil : .activationFailed)
    audioInterruption.canResume = audioInterruption.suppression == nil
    guard audioInterruption.canResume else {
      emitAudioSessionUpdate()
      return
    }
    audioInterruption.state = .inactive
    refreshIntent()
    do { try await playPlayback() } catch { audioInterruption.canResume = false }
    if audioInterruption.episode?.token == token {
      audioInterruption.canResume = false
      if let suppressed = denial() {
        audioInterruption.suppression = suppressed
        audioInterruption.canResume = false
      }
      emitAudioSessionUpdate()
    }
  }
  private var sourceIncarnation: UInt64 = 0
  private var pipBinding: UUID?
  private var pipBindingGate: PictureInPictureBindingGate?
  func setPictureInPictureBindingGate(_ gate: PictureInPictureBindingGate, binding: UUID) -> Bool {
    guard pipBinding == binding else {
      gate.invalidate(.invalidated)
      return false
    }
    pipBindingGate = gate
    return true
  }
  func connectPictureInPicture(
    _ handle: VideoRendererHandle, binding: UUID,
    sourceIncarnation expected: UInt64
  ) async throws {
    guard source != nil, sourceIncarnation == expected, pipBinding == nil else {
      throw PictureInPictureFailure.notPossible
    }
    pipBinding = binding
    let attached = await output.attachPictureInPicture(handle, binding: binding)
    guard attached, pipBinding == binding, sourceIncarnation == expected else {
      await disconnectPictureInPicture(binding: binding)
      throw PictureInPictureFailure.cancelled
    }
    await setPictureInPicturePrepared(true)
  }
  func setPictureInPicturePresentation(
    _ state: PictureInPictureState,
    binding: UUID, sourceIncarnation expected: UInt64
  ) async -> Bool {
    func current() -> Bool {
      pipBinding == binding && sourceIncarnation == expected && pipBindingGate?.isValid != false
    }
    guard current() else { return false }
    if state == .starting || state == .active {
      await setPictureInPictureEnabled(true)
      guard current(), pipEnabled else { return false }
      await setPictureInPictureActive(state == .active)
    } else {
      await setPictureInPictureActive(false)
      guard current() else { return false }
      await setPictureInPictureEnabled(false)
      guard current() else { return false }
      await setPictureInPicturePrepared(true)
    }
    return current()
  }
  func disconnectPictureInPicture(binding: UUID) async {
    guard pipBinding == binding else { return }
    pipBinding = nil
    pipBindingGate?.invalidate(.invalidated)
    pipBindingGate = nil
    await setPictureInPictureActive(false)
    await setPictureInPictureEnabled(false)
    await setPictureInPicturePrepared(false)
    _ = await output.attachPictureInPicture(nil, binding: nil)
  }
  /// The estimated span of a recording without a seekable range, such as MMT, in the
  /// playback clock's domain.
  private static func observedRange(_ time: RecordingTimeInformation?) -> SeekTimeRange? {
    guard let time, !time.mediaTimelineDiscontinuous, let start = time.observedStart,
      let end = time.observedEnd
    else { return nil }
    return SeekTimeRange(evidence: .observedMedia, start: start, end: end)
  }
  /// The displayed PiP frame is observed only when asked, because reading it copies the
  /// frame from the renderer and only an active PiP window checks it.
  func pictureInPicturePlaybackSnapshot(observingVideo: Bool = true) async
    -> PictureInPicturePlaybackSnapshot
  {
    let token = generation
    let incarnation = sourceIncarnation
    let timeline = epoch
    let position = PlaybackTime(await output.currentTime, epoch: timeline)
    let hasFrozen = await pipBranch.hasFrozen
    let latestVideo = history.samples.last { $0.kind == .video }
      .flatMap { CMSampleBufferGetImageBuffer($0.sample) }
    let oversized = latestVideo.map { !PiPVideoBranch.supports($0) } ?? false
    let failure = await pipBranch.lastFailure ?? (oversized ? .notSupported : nil)
    let submitted = await pipBranch.submittedEnd.isNumeric
    let hasObserved: Bool
    if observingVideo, case .available = await pipBranch.observation() {
      hasObserved = true
    } else {
      hasObserved = false
    }
    let coherent = token == generation && incarnation == sourceIncarnation && timeline == epoch
    let range = PictureInPictureRange.make(
      hasContent: coherent && source != nil
        && state != .idle && state != .failed
        && (((seeking?.hasVideo ?? hasVideoOutput) && videoIntent.requested != .disabled)
          || hasFrozen),
      live: source?.isLive ?? false,
      known: seeking?.range ?? catalog?.capabilities.knownTimeRange
        ?? Self.observedRange(positionTracker.current.recordingTime),
      current: position)
    return PictureInPicturePlaybackSnapshot(
      sourceIncarnation: incarnation, generation: token, epoch: timeline,
      effectiveRate: intent.rate,
      paused: !(seeking?.resume ?? (state == .playing || state == .buffering)),
      ended: coherent && state == .ended, range: range,
      capabilityRevision: catalog?.capabilities.revision ?? 0, failure: failure,
      coherent: coherent,
      hasSource: incarnation == sourceIncarnation && source != nil
        && state != .idle && state != .failed,
      submittedVideo: coherent && submitted, observedVideo: coherent && hasObserved)
  }
  func pictureInPictureSetPlaying(_ playing: Bool, sourceIncarnation expected: UInt64) async {
    guard sourceIncarnation == expected, source != nil else { return }
    if playing { try? await play() } else { await pause() }
  }
  func pictureInPictureSkip(
    _ interval: CMTime, sourceIncarnation expected: UInt64,
    capabilityRevision: UInt64, seekMode: RecordingSeekMode = .approximate
  ) async -> PictureInPictureSeekReceipt? {
    guard interval.isNumeric, sourceIncarnation == expected, let catalog,
      catalog.capabilities.revision == capabilityRevision,
      seekMode == .approximate || catalog.capabilities.timeSeek == .available,
      let range = catalog.capabilities.knownTimeRange
        ?? Self.observedRange(positionTracker.current.recordingTime)
    else { return nil }
    let token = generation
    let position = await output.currentTime
    guard token == generation, sourceIncarnation == expected,
      self.catalog?.capabilities.revision == capabilityRevision
    else { return nil }
    let target = CMTimeAdd(position, interval)
    guard target.isNumeric, CMTimeCompare(target, range.start.cmTime) >= 0,
      CMTimeCompare(target, range.end.cmTime) < 0
    else { return nil }
    do {
      let result: SeekResult
      if seekMode == .exact, catalog.mmtService != true {
        let time = PlaybackTime(target, epoch: 0)
        result = try await performSeek(.mediaTime(time), requested: time)
      } else {
        guard let origin = continuousRecordingOrigin(informationPublication()) else { return nil }
        let elapsed = CMTimeSubtract(target, origin.cmTime)
        result = try await seek(toElapsed: PlaybackTime(elapsed, epoch: 0), mode: seekMode)
      }
      guard sourceIncarnation == expected, result.actual.epoch == epoch else { return nil }
      return PictureInPictureSeekReceipt(
        sourceIncarnation: expected, generation: generation, epoch: epoch)
    } catch { return nil }
  }
  private var inlinePresentationVisible = true
  private var inlineRestoring = false
  private var inlineRestoreOperation: UUID?
  private var pipActualActive = false
  private var normalActivity = PlaybackOutputActivity.active
  private var outputRouteRevision: UInt64 = 0
  public func outputActivity(output: CaptionOutputID = .normal) -> OutputActivitySnapshot {
    .init(
      activity: output == .normal
        ? normalActivity
        : pipEnabled ? .active : pipPrepared ? .suspended : .inactive,
      routeRevision: outputRouteRevision)
  }
  func setInlinePresentationVisible(_ visible: Bool) async {
    inlinePresentationVisible = visible
    if !visible {
      inlineRestoring = false
      inlineRestoreOperation = nil
    }
    if let binding = pipBinding {
      await output.setPictureInPictureRecoveryEligible(
        pipPrepared && (visible || pipEnabled), binding: binding)
    }
    await reconcileOutputActivity()
    if visible { _ = await recoverPictureInPictureIfNeeded() }
  }
  func setPictureInPictureActive(_ active: Bool) async {
    pipActualActive = active
    if !active {
      inlineRestoring = false
      inlineRestoreOperation = nil
    }
    await reconcileOutputActivity()
  }
  func restoreInlinePresentation(
    binding: UUID, sourceIncarnation expected: UInt64,
    deadline: ContinuousClock.Instant = .now + .seconds(1)
  ) async -> Bool {
    guard pipBinding == binding, sourceIncarnation == expected, source != nil,
      pipBindingGate?.isValid != false,
      !Task.isCancelled, .now < deadline
    else { return false }
    let operation = UUID()
    inlineRestoreOperation = operation
    inlinePresentationVisible = true
    inlineRestoring = true
    let expiry = Task { [weak self] in
      do { try await Task.sleep(until: deadline) } catch {
        // Parent cancellation wakes revocation. Normal cleanup releases
        // UUID ownership before cancelling this task.
      }
      await self?.revokeInlineRestoration(operation)
    }
    defer {
      assert(inlineRestoreOperation != operation)
      expiry.cancel()
    }
    return await withTaskCancellationHandler {
      let restored = await attemptInlineRestoration(
        binding: binding, sourceIncarnation: expected,
        operation: operation, deadline: deadline)
      guard inlineRestoreOperation == operation else {
        expiry.cancel()
        await expiry.value
        return false
      }
      guard restored, !Task.isCancelled, .now < deadline else {
        await revokeInlineRestoration(operation)
        return false
      }
      inlineRestoreOperation = nil
      return true
    } onCancel: {
      expiry.cancel()
    }
  }
  private func revokeInlineRestoration(_ operation: UUID) async {
    guard inlineRestoreOperation == operation else { return }
    inlineRestoreOperation = nil
    inlineRestoring = false
    await reconcileOutputActivity()
  }
  private func attemptInlineRestoration(
    binding: UUID, sourceIncarnation expected: UInt64,
    operation: UUID, deadline: ContinuousClock.Instant
  ) async -> Bool {
    let deliveredBefore = deliveredVideoFrames
    let token = generation
    let timeline = epoch
    let selection = videoRevision
    let routeBefore = outputRouteRevision
    let route = routeBefore &+ (normalActivity == .active ? 0 : 1)
    var seeded = await reconcileOutputActivity(deadline: deadline)
    guard inlineRestoreOperation == operation, pipBinding == binding,
      sourceIncarnation == expected, normalActivity == .active, pipBindingGate?.isValid != false,
      token == generation, timeline == epoch, selection == videoRevision,
      route == outputRouteRevision, !Task.isCancelled, .now < deadline
    else { return false }
    if outputRouteRevision == routeBefore {
      seeded = await seedInlinePresentation(
        route: outputRouteRevision, generation: generation,
        deadline: deadline)
    }
    guard token == generation, timeline == epoch, selection == videoRevision,
      inlineRestoreOperation == operation, route == outputRouteRevision,
      !Task.isCancelled, .now < deadline
    else { return false }
    _ = await pump()
    guard inlineRestoreOperation == operation, pipBinding == binding,
      sourceIncarnation == expected, normalActivity == .active, pipBindingGate?.isValid != false,
      token == generation, timeline == epoch, selection == videoRevision,
      route == outputRouteRevision
    else { return false }
    let clock = await output.currentTime
    guard inlineRestoreOperation == operation, pipBinding == binding,
      sourceIncarnation == expected, normalActivity == .active, pipBindingGate?.isValid != false,
      generation == token, epoch == timeline, outputRouteRevision == route,
      selection == videoRevision
    else { return false }
    let pumped = normalVideoReceipt.flatMap { $0.delivery > deliveredBefore ? $0 : nil }
    func current(_ receipt: NormalVideoReceipt?) -> Bool {
      guard let receipt, receipt.route == route, receipt.generation == token,
        receipt.epoch == timeline, receipt.videoRevision == videoRevision,
        receipt.nativeEpoch == nativeEpoch, receipt.track == videoSelectionSnapshot.appliedTrack,
        clock.isNumeric, receipt.pts.isNumeric, CMTimeCompare(receipt.pts, clock) <= 0
      else { return false }
      return state == .paused || (receipt.end.isNumeric && CMTimeCompare(clock, receipt.end) < 0)
    }
    return !Task.isCancelled && .now < deadline
      && (holdingFrozen || current(seeded) || current(pumped))
  }
  @discardableResult private func reconcileOutputActivity(
    deadline: ContinuousClock.Instant = .now + .seconds(1)
  ) async -> NormalVideoReceipt? {
    let next: PlaybackOutputActivity =
      pipActualActive && !inlineRestoring
      ? .suspended
      : inlinePresentationVisible ? .active : .inactive
    guard next != normalActivity else { return nil }
    var seeded: NormalVideoReceipt?
    normalActivity = next
    outputRouteRevision &+= 1
    let route = outputRouteRevision
    let token = generation
    captionClockRequest = nil
    await captionPresentation.setActivity(next)
    await captionCoordinator.setNormalActive(next == .active)
    guard route == outputRouteRevision, token == generation else { return nil }
    let ready = await output.setNormalActivity(.init(activity: next, routeRevision: route))
    guard ready, route == outputRouteRevision, token == generation else { return nil }
    if next != .active {
      history.suspendNormalVideo()
      replay.removeAll { $0.kind == .video }
      holdingFrozen = false
      captionResults.removeAll()
    } else {
      let clock = await output.currentTime
      guard route == outputRouteRevision, token == generation else { return nil }
      for media in history.piPHandoverVideo()
      where CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(media.sample), clock) > 0
        && !replay.contains(where: { $0 === media })
      {
        replay.append(media)
      }
      replay.sort {
        CMTimeCompare(
          CMSampleBufferGetPresentationTimeStamp($0.sample),
          CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
      }
      captionResults.removeAll()
      captionPresentation.revise(captionScope)
      captionPresentation.setVisible(
        [CaptionPlane.caption, .superimpose].contains {
          captionSettings[$0]?.visible ?? true
        })
      seeded = await seedInlinePresentation(route: route, generation: token, deadline: deadline)
      guard route == outputRouteRevision, token == generation else { return nil }
      requestCaptions(at: await output.currentTime)
    }
    guard route == outputRouteRevision, token == generation else { return nil }
    run?.worker.events.admission.setNormalActive(next == .active)
    informationChanged(force: true)
    wake.signal()
    _ = await pump()
    return seeded
  }
  @discardableResult private func seedInlinePresentation(
    route: UInt64, generation token: UInt64,
    deadline: ContinuousClock.Instant = .now + .seconds(1)
  ) async -> NormalVideoReceipt? {
    guard let catalog, normalActivity == .active else { return nil }
    let allowingFrozen = livePhase == .suspended
    let timeline = epoch
    let incarnation = sourceIncarnation
    let operation = inlineRestoreOperation
    let gate = audioRouteGateRevision
    let retryDeadline = min(deadline, .now + .seconds(1))
    func current() -> Bool {
      !Task.isCancelled && .now < retryDeadline && sourceIncarnation == incarnation
        && generation == token && epoch == timeline && outputRouteRevision == route
        && normalActivity == .active && inlineRestoreOperation == operation
        && (operation == nil || pipBindingGate?.isValid != false)
        && audioRouteGateRevision == gate && state != .idle && state != .failed
    }
    let clock = await output.currentTime
    guard current() else { return nil }
    let scope = PresentationScope(sourceID: catalog.sourceID, generation: token, epoch: timeline)
    if !allowingFrozen, let nativeEpoch, let track = videoSelectionSnapshot.appliedTrack,
      let media = history.currentVideo(
        at: clock, scope: scope, nativeEpoch: nativeEpoch,
        trackID: track, videoRevision: videoRevision, stationary: state == .paused),
      acceptsVideo(media)
    {
      guard
        await enqueueInlineSeed(
          media, deadline: retryDeadline,
          isCurrent: current)
      else { return nil }
      return recordNormalVideoAcceptance(media)
    }
    guard
      let seed = await pipBranch.inlineSeed(
        at: clock, scope: scope, allowingFrozen: allowingFrozen,
        stationary: state != .playing && state != .buffering),
      current(),
      allowingFrozen
        || (seed.identity.nativeEpoch == nativeEpoch
          && seed.identity.trackID == videoSelectionSnapshot.appliedTrack)
    else { return nil }
    if allowingFrozen {
      let receipt = await pipBranch.captionReceipt(scope: pipCaptionScope)
      let proof = await pipBranch.clockProof(for: seed.identity)
      guard token == generation, route == outputRouteRevision, livePhase == .suspended,
        receipt.frozen, let caption = receipt.caption
      else { return nil }
      let bytes = CVPixelBufferGetDataSize(seed.pixelBuffer)
      guard bytes <= limits.maxMediaBytes, bytes <= limits.maxRetainedOutputBytes else {
        return nil
      }
      let displayed = await output.displayForm(DisplaySample(sample: seed.sample))
      let restored = await output.restoreInlineFrozen(
        sample: seed.sample, displayed: displayed.sample,
        bytes: bytes, identity: seed.identity, captions: captionPresentation,
        captionScope: captionScope, proof: proof)
      guard restored, token == generation, route == outputRouteRevision, normalActivity == .active
      else { return nil }
      holdingFrozen = true
      history.reserveFrozenVideo(bytes: bytes)
      await resolveCaptionGeometry(
        video: CaptionVideoGeometry.read(seed.sample),
        at: caption.position ?? seed.identity.pts, identity: seed.identity)
      guard token == generation, route == outputRouteRevision, holdingFrozen else { return nil }
      await captionCoordinator.requestFrozen(caption, identity: seed.identity, scope: captionScope)
      return nil
    }
    guard let nativeEpoch else { return nil }
    let proof = await pipBranch.clockProof(for: seed.identity)
    guard current() else { return nil }
    let media = OwnedMedia(
      sample: seed.sample, kind: .video, trackID: seed.identity.trackID,
      nativeEpoch: nativeEpoch, formatID: 0, bytes: CVPixelBufferGetDataSize(seed.pixelBuffer),
      videoRevision: videoRevision, workerGeneration: token, sampleID: seed.identity.sampleID,
      clockProof: proof ?? evidence.proof(for: seed.identity))
    guard acceptsVideo(media), case .available = history.admission(media) else { return nil }
    guard
      await enqueueInlineSeed(
        media, deadline: retryDeadline,
        isCurrent: {
          guard current(), case .available = history.admission(media) else { return false }
          return true
        })
    else { return nil }
    history.append(media)
    return recordNormalVideoAcceptance(media)
  }
  private struct NormalVideoReceipt {
    let delivery: Int
    let route: UInt64
    let generation: UInt64
    let epoch: UInt64
    let videoRevision: UInt64
    let nativeEpoch: UInt64
    let track: PlaybackTrackID
    let pts: CMTime
    let end: CMTime
  }
  private var normalVideoReceipt: NormalVideoReceipt?
  private func recordNormalVideoAcceptance(_ media: OwnedMedia) -> NormalVideoReceipt {
    deliveredVideoFrames += 1
    history.recordVideoAcceptance(
      media,
      scope: PresentationScope(
        sourceID: media.trackID.sourceID, generation: generation, epoch: epoch),
      route: outputRouteRevision)
    let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
    let receipt = NormalVideoReceipt(
      delivery: deliveredVideoFrames, route: outputRouteRevision,
      generation: generation, epoch: epoch, videoRevision: media.videoRevision,
      nativeEpoch: media.nativeEpoch, track: media.trackID, pts: pts,
      end: CMTimeAdd(pts, CMSampleBufferGetDuration(media.sample)))
    normalVideoReceipt = receipt
    return receipt
  }
  private struct InlineSeedSample: @unchecked Sendable {
    let sample: CMSampleBuffer
  }
  private func enqueueInlineSeed(
    _ media: OwnedMedia,
    deadline: ContinuousClock.Instant, isCurrent: () -> Bool
  ) async -> Bool {
    var sample = media.sample
    if state == .paused {
      var copy: CMSampleBuffer?
      guard
        CMSampleBufferCreateCopy(
          allocator: nil, sampleBuffer: sample,
          sampleBufferOut: &copy) == noErr, let copy
      else { return false }
      if let attachments = CMSampleBufferGetSampleAttachmentsArray(
        copy,
        createIfNecessary: true) as? [NSMutableDictionary]
      {
        attachments.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
      }
      sample = copy
    }
    let submitted = InlineSeedSample(sample: sample)
    func valid() -> Bool {
      isCurrent() && acceptsVideo(media) && media.nativeEpoch == nativeEpoch
        && media.trackID == videoSelectionSnapshot.appliedTrack
    }
    while valid() {
      let clock = await output.currentTime
      guard valid(), clock.isNumeric else { return false }
      let pts = CMSampleBufferGetPresentationTimeStamp(sample)
      let end = CMTimeAdd(pts, CMSampleBufferGetDuration(sample))
      guard pts.isNumeric, CMTimeCompare(pts, clock) <= 0,
        state == .paused || (end.isNumeric && CMTimeCompare(clock, end) < 0)
      else { return false }
      let result =
        mapsForDisplay(submitted.sample)
        ? await output.enqueueNormalVideo(
          submitted.sample, epoch: epoch,
          revision: media.videoRevision)
        : await output.enqueueVideo(
          submitted.sample, output: .normal, epoch: epoch,
          revision: media.videoRevision)
      guard valid() else { return false }
      switch result {
      case .accepted: return true
      case .failed, .stale: return false
      case .backpressure:
        // Flush completion can precede native enqueue capacity. This wait belongs
        // only to this bounded hand-off; paused playback has no media pump to retry it.
        do { try await Task.sleep(until: min(deadline, .now + .milliseconds(10))) } catch {
          return false
        }
        guard valid() else { return false }
      }
    }
    return false
  }
  private var pipPrepared = false
  func setPictureInPicturePrepared(_ prepared: Bool) async {
    let token = generation
    if pipPrepared != prepared { outputRouteRevision &+= 1 }
    pipPrepared = prepared
    await pipBranch.setPrepared(prepared)
    if let binding = pipBinding {
      await output.setPictureInPictureRecoveryEligible(
        prepared && (inlinePresentationVisible || pipEnabled), binding: binding)
    }
    if prepared { _ = await recoverPictureInPictureIfNeeded() }
    guard token == generation, pipPrepared == prepared, prepared, !pipEnabled else { return }
    let clock = await output.currentTime
    guard token == generation, pipPrepared, !pipEnabled else { return }
    if let seed = history.samples.last(where: {
      $0.kind == .video && acceptsVideo($0)
        && CMTimeCompare(CMSampleBufferGetPresentationTimeStamp($0.sample), clock) <= 0
    }), let catalog {
      await pipBranch.offerSeed(
        seed, scope: .init(sourceID: catalog.sourceID, generation: token, epoch: epoch),
        stationary: state != .playing && state != .buffering)
    }
  }
  private var pipEnabled = false
  /// Whether PiP video carries captions. `.off` shows the decoded picture as it is, so PiP
  /// costs what normal playback does and can read as far ahead.
  public private(set) var pictureInPictureCaptions = PictureInPictureCaptions.burnedIn
  public func setPictureInPictureCaptions(_ value: PictureInPictureCaptions) async {
    guard value != pictureInPictureCaptions else { return }
    pictureInPictureCaptions = value
    await captionCoordinator.setPictureInPictureBurned(value == .burnedIn)
    await pipBranch.setBurnsCaptions(value == .burnedIn)
    run?.worker.events.admission.configurePiP(
      enabled: pipEnabled, ready: pipReady, leadFrames: pipLeadFrames)
    wake.signal()
  }
  /// About 0.27 s at 60 frames per second. Borrowed frames ahead, the retained history
  /// and jobs stay within the PiP budget's 32 owners; burned-in captions keep the
  /// in-flight bound for the saved source and the composition destination.
  private var pipLeadFrames: Int { pictureInPictureCaptions == .off ? 16 : 0 }
  private var pipTransition: (id: UUID, enabled: Bool)?
  private var pipReady = true
  private lazy var pipBranch = PiPVideoBranch(
    output: output, captions: captionCoordinator, limits: limits,
    capacity: { [weak self] ready in await self?.pipCapacityChanged(ready) },
    failureChanged: { [weak self] in await self?.pipFailureChanged() })
  private func pipFailureChanged() { pipBindingGate?.signal() }
  func setPictureInPictureEnabled(_ enabled: Bool) async {
    if pipTransition?.enabled == enabled { return }
    guard pipEnabled != enabled || pipTransition != nil else { return }
    let operation = UUID()
    pipTransition = (operation, enabled)
    defer { if pipTransition?.id == operation { pipTransition = nil } }
    if !enabled { outputRouteRevision &+= 1 }
    let token = generation
    let timeline = epoch
    let selection = videoRevision
    func current() -> Bool {
      pipTransition?.id == operation && generation == token && epoch == timeline
        && videoRevision == selection
    }
    if enabled {
      if let catalog {
        pending.deferVideoForPiP(
          scope: .init(
            sourceID: catalog.sourceID,
            generation: token, epoch: timeline))
      }
    } else {
      history.cancelPiPHandover()
      pending.cancelDeferredPiP()
    }
    if let binding = pipBinding {
      await output.setPictureInPictureRecoveryEligible(
        enabled || (pipPrepared && inlinePresentationVisible), binding: binding)
    }
    if enabled, !(await recoverPictureInPictureIfNeeded(activating: true)) { return }
    guard current() else { return }
    if enabled { outputRouteRevision &+= 1 }
    let position = await output.currentTime
    guard current() else { return }
    if enabled, state == .playing || state == .buffering,
      let catalog, let nativeEpoch, let track = videoSelectionSnapshot.appliedTrack
    {
      history.beginPiPHandover(
        scope: .init(sourceID: catalog.sourceID, generation: token, epoch: timeline),
        nativeEpoch: nativeEpoch, track: track, selection: selection)
    }
    pipEnabled = enabled
    await pipBranch.setEnabled(enabled)
    guard current(), pipEnabled == enabled else { return }
    run?.worker.events.admission.configurePiP(
      enabled: enabled, ready: pipReady, leadFrames: pipLeadFrames)
    if enabled, state == .playing || state == .buffering {
      await pumpPiPHandover(at: position, activation: operation)
      return
    }
    if !enabled, normalActivity != .active { history.removeVideo() }
    let candidates = history.samples.filter { $0.kind == .video && acceptsVideo($0) }
    let seed =
      candidates.last(where: {
        CMTimeCompare(CMSampleBufferGetPresentationTimeStamp($0.sample), position) <= 0
      }) ?? candidates.first
    if enabled, let catalog, let seed {
      await pipBranch.offer(
        seed,
        scope: PresentationScope(
          sourceID: catalog.sourceID, generation: generation, epoch: epoch),
        captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
        stationary: state != .playing && state != .buffering)
    }
  }

  private func pumpPiPHandover(at position: CMTime, activation: UUID? = nil) async {
    guard pipEnabled, state == .playing || state == .buffering,
      pipTransition == nil || pipTransition?.id == activation,
      let catalog, let id = history.pipHandoverID
    else { return }
    let token = generation
    let timeline = epoch
    let selection = videoRevision
    for _ in 0..<(limits.maxPiPInFlight + limits.maxPiPPending) {
      guard
        let media = history.nextPiPHandover(
          at: position,
          leadFrames: limits.maxPiPInFlight)
      else { return }
      guard acceptsVideo(media), media.nativeEpoch == nativeEpoch,
        media.trackID == videoSelectionSnapshot.appliedTrack
      else {
        history.cancelPiPHandover()
        return
      }
      let result = await pipBranch.offer(
        media,
        scope: .init(sourceID: catalog.sourceID, generation: token, epoch: timeline),
        captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
        order: .ordered)
      guard pipEnabled, generation == token, epoch == timeline,
        videoRevision == selection, history.pipHandoverID == id
      else { return }
      switch result {
      case .admitted: history.admitPiPHandover(media, id: id)
      case .backpressure: return
      case .stale: return
      }
    }
  }

  private struct PiPRecoveryKey: Equatable {
    let binding: UUID
    let source: UInt64
    let generation: UInt64
    let epoch: UInt64
    let selection: UInt64
    let route: UInt64
    let operation: UInt64
  }
  private var pipRecovery: (id: UUID, key: PiPRecoveryKey, task: Task<Bool, Never>)?
  private func recoverPictureInPictureIfNeeded(activating: Bool = false) async -> Bool {
    guard let binding = pipBinding, pipBindingGate?.isValid != false, pipPrepared,
      source != nil, state != .idle, state != .failed
    else { return true }
    guard inlinePresentationVisible || pipEnabled || activating else { return false }
    let key = PiPRecoveryKey(
      binding: binding, source: sourceIncarnation,
      generation: generation, epoch: epoch, selection: videoRevision, route: outputRouteRevision,
      operation: userOperationRevision)
    func current() -> Bool {
      pipBinding == key.binding && sourceIncarnation == key.source
        && generation == key.generation && epoch == key.epoch && videoRevision == key.selection
        && outputRouteRevision == key.route && userOperationRevision == key.operation && pipPrepared
        && pipBindingGate?.isValid != false
        && (inlinePresentationVisible || pipEnabled || activating)
        && state != .idle && state != .failed && !Task.isCancelled
    }
    if let recovery = pipRecovery, recovery.key == key {
      return await recovery.task.value && current()
    }
    guard await output.pictureInPictureVideoRequiresFlush else { return current() }
    guard current(), let renderer = await output.pictureInPictureRendererScope(binding: binding),
      current(), let catalog
    else { return false }
    let id = UUID()
    let task = Task { [self] in
      guard current() else { return false }
      let position = await output.currentTime
      guard current() else { return false }
      let scope = PresentationScope(
        sourceID: catalog.sourceID, generation: key.generation, epoch: key.epoch)
      let media = nativeEpoch.flatMap { nativeEpoch in
        videoSelectionSnapshot.appliedTrack.flatMap { track in
          history.currentVideo(
            at: position, scope: scope, nativeEpoch: nativeEpoch,
            trackID: track, videoRevision: key.selection, stationary: state == .paused)
        }
      }
      let recovered = await pipBranch.recoverRenderer(
        renderer, at: position,
        scope: scope, media: media, stationary: state != .playing && state != .buffering,
        allowingFrozen: livePhase == .suspended)
      guard current() else { return false }
      if recovered, pipEnabled {
        history.resetPiPHandoverProgress()
        await pipBranch.recomposeRecoverySeed(
          scope: scope, captionScope: pipCaptionScope,
          timeline: captions, catalog: catalog, videoRevision: key.selection,
          stationary: state != .playing && state != .buffering)
        guard current() else { return false }
      }
      wake.signal()
      return recovered
    }
    pipRecovery = (id, key, task)
    let result = await task.value
    if pipRecovery?.id == id { pipRecovery = nil }
    return result && current()
  }

  private func pipCapacityChanged(_ ready: Bool) {
    pipReady = ready
    run?.worker.events.admission.configurePiP(
      enabled: pipEnabled, ready: ready, leadFrames: pipLeadFrames)
    wake.signal()
  }
  func pictureInPictureFailure() async -> PictureInPictureFailure? { await pipBranch.lastFailure }
  func pictureInPictureUsage() async -> PiPVideoBranch.Usage { await pipBranch.usage }
  private let captionPresentation: CaptionPresentationMailbox
  private var captionScope: CaptionScope {
    CaptionScope(
      generation: generation, revision: captionRevision &+ normalCaptionGeometryRevision)
  }
  private var pipCaptionScope: CaptionScope {
    CaptionScope(generation: generation, revision: captionRevision)
  }
  private let workerFactory: @Sendable () -> any MediaWorking
  private let limits: PlaybackLimits
  private let captionBudget: CaptionBudget?
  /// Outlives each worker, because a seek replaces the worker and keeps the silences.
  nonisolated let commercialDetector = CommercialDetector()
  private var commercialTrack: PlaybackTrackID?
  private var commercialSkipConfiguration = CommercialSkipConfiguration()
  private var commercialNotificationsSuspended = false
  private var commercialSkipPhase = CommercialSkipPhase.idle
  private var commercialSkipUndo: CommercialSkipUndo?
  private var commercialSkipIdentity: UInt64 = 0
  private var commercialSkipCompletion: CheckedContinuation<CommercialSkipResult, Never>?
  private var commercialSkipReader: CommercialProbeReader?
  private var commercialSkipWaiter: Task<Void, Never>?
  #if DEBUG
    private var commercialSkipAfterPosition: (@Sendable () async -> Void)?
    func setCommercialSkipAfterPosition(_ hook: (@Sendable () async -> Void)?) {
      commercialSkipAfterPosition = hook
    }
    var commercialSkipIsSeeking: Bool {
      if case .seeking = commercialSkipPhase { true } else { false }
    }
    var commercialSkipIsWalking: Bool {
      if case .walking = commercialSkipPhase { true } else { false }
    }
    private(set) var lastCommercialWalkEffort: KirinoCommercialSearchEffort?
    private var commercialSkipAfterWalk: (@Sendable () async -> Void)?
    var commercialUndoSnapshot: UInt64? { commercialSkipUndo?.origin.byteOffset }
    var commercialSkipIsWaiting: Bool {
      if case .waiting = commercialSkipPhase { true } else { false }
    }
    func setCommercialSkipAfterWalk(_ hook: (@Sendable () async -> Void)?) {
      commercialSkipAfterWalk = hook
    }
    func simulateFailure() { fail(.failed(code: -1)) }
  #endif
  private var run: Run?
  private var retirement: Task<Void, Never>?
  private var activeGenerations: Set<UInt64> = []
  private var consumer: Task<Void, Never>?
  private var selectionConsumer: Task<Void, Never>?
  private var informationConsumer: Task<Void, Never>?
  private var timer: (id: UUID, task: Task<Void, Never>)?
  private var operationDeadline: Task<Void, Never>?
  private let wake = PlaybackWake()
  private let intent = PlaybackIntent()
  private var playbackRate: Double = 1
  private var dvrTemporaryRate: Double?
  /// The rate media is consumed at, which differs from the chosen one while catching up.
  private var consumptionRate: Double { dvrTemporaryRate ?? playbackRate }
  private var dvrReturnID: UUID?
  private var dvrReturnGate: DVRReturnCommitGate?
  private var dvrPlaybackMode = DVRPlaybackMode.history
  private var dvrReturnProgress: DVRReturnProgress?
  private nonisolated let dvrReturnNotices = DVRReturnUpdates()
  public nonisolated func dvrReturnUpdates() -> AsyncStream<DVRReturnProgress> {
    dvrReturnNotices.stream()
  }
  private var audioRevision: UInt64 = 0
  private var audioIntent = TrackSelectionIntent.automatic
  public private(set) var audioSelectionSnapshot = SelectionSnapshot.initial {
    didSet {
      if oldValue != audioSelectionSnapshot {
        recordingSeekRate = nil
        informationTrackRevision &+= 1
        publishInformationNotice()
      }
    }
  }
  // Automatic handovers change track identity without revoking the source/control permit.
  private struct TrackOutputPermit {
    let sourceID: PlaybackSourceID
    let revision: UInt64
  }
  private var audioPermit: TrackOutputPermit?
  private var audioAccepted: Bool { audioPermit != nil }
  private var videoRevision: UInt64 = 0
  private var videoIntent = TrackSelectionIntent.automaticVideo
  public private(set) var videoSelectionSnapshot = SelectionSnapshot.initialVideo {
    didSet {
      if oldValue != videoSelectionSnapshot {
        recordingSeekRate = nil
        informationTrackRevision &+= 1
        publishInformationNotice()
      }
    }
  }
  private var videoPermit: TrackOutputPermit?
  private var videoAccepted: Bool { videoPermit != nil }
  private var preparing: CheckedContinuation<PlaybackCatalog, Error>?
  private var dvrPreparationPending = false
  private var seeking: Seeking?
  private var completingSeek: CheckedContinuation<SeekResult, Error>?
  private var source: PreparedSource? {
    didSet {
      if source !== oldValue {
        retireMMTApplication()
        recoveryStates.removeAll(keepingCapacity: true)
      }
    }
  }
  private var dvrFirstPresented:
    (generation: UInt64, snapshot: PresentationSnapshot, proof: NativeClockProof)?
  private var service = PlaybackServiceSelector.automatic
  private var sourceEpochFloor: UInt64 = 0
  private var catalog: PlaybackCatalog? {
    didSet {
      if oldValue?.observation != catalog?.observation
        || oldValue?.revision != catalog?.revision
      {
        informationTrackRevision &+= 1
        publishInformationNotice()
      }
    }
  }
  private var pending: PendingMedia
  private enum Startup { case waitingForAudio, waitingForMedia, running }
  private var startup = Startup.waitingForMedia
  private var anchored = false
  private var sourceClockAnchored = false
  private var nativeEpoch: UInt64?
  private var inputEnded = false
  private var audioSupply = TrackSupply(), videoSupply = TrackSupply()
  private var acquisitionBytes: UInt64 = 0
  private var terminalFailure: PlaybackFailure?
  private var terminalDiagnostic: PlaybackDiagnostic?
  private var terminalWorker: PlaybackWorkerFailureState?
  private var pipSubmittedEnd = CMTime.invalid
  private var lastEnd: CMTime {
    [
      audioAccepted ? audioSupply.submittedEnd : .invalid,
      videoAccepted ? videoSupply.submittedEnd : .invalid,
      pipEnabled && videoAccepted ? pipSubmittedEnd : .invalid,
    ]
    .filter(\.isNumeric).max { CMTimeCompare($0, $1) < 0 } ?? .invalid
  }
  private var pumping = false
  private let pumpFinished = PlaybackWake()
  private var pumpRequested = false
  private enum PumpStepResult { case progress, backpressure, stopped }
  private var evidence: MediaEvidenceHistory
  private var history: OutputHistory
  private var replay: [OwnedMedia] = []
  private var outputRecovering = false
  private var lateAudioRefusedSince: ContinuousClock.Instant?
  private var outputMonitor: Task<Void, Never>?
  private let eventSubscribers = PlaybackEventSubscribers()

  /// `deinterlace` is fixed for the session and applies to every playback it opens,
  /// including recording seeks, live reconnection and DVR.
  public init(
    connectionTimeout: Duration = .seconds(60), deinterlace: DeinterlaceMode = DeinterlaceMode()
  ) async {
    imageRenderer = { try ImageCapture.render($0, request: $1, captionRaster: $2) }
    let chosen = PlaybackLimits(connectionTimeout: connectionTimeout)
    limits = chosen
    captionBudget = CaptionBudget(limits: chosen)
    videoImageBudget = try? VideoImageBudget(limits: chosen)
    evidence = MediaEvidenceHistory(
      maxRecordsPerKind: chosen.maxPendingMedia + chosen.maxRetainedOutputFrames + 1)
    pending = PendingMedia(limits: chosen)
    history = OutputHistory(
      maxFrames: chosen.maxRetainedOutputFrames, maxBytes: chosen.maxRetainedOutputBytes)
    let surface = await VideoSurface()
    videoSurface = surface
    output = await OutputActor.run { AppleOutput(video: surface.renderer) }
    let overlay = CaptionOverlay()
    captionOverlay = overlay
    captionPresentation = CaptionPresentationMailbox(
      apply: { $0.apply(to: overlay, surface: surface) },
      coverIsReady: { surface.coverIsReady },
      didApply: { [invalidations = informationExecutor.invalidations] in invalidations.signal() })
    workerFactory = { MediaWorker(limits: chosen, deinterlace: deinterlace) }
  }

  @MainActor public var displayLayer: AVSampleBufferDisplayLayer? {
    videoSurface?.layer
  }

  init(
    output: AppleOutput, limits: PlaybackLimits = PlaybackLimits(),
    coverIsReady: @escaping @MainActor @Sendable () -> Bool = { true },
    imageRenderer:
      @escaping @Sendable (DisplayImageSource, ImageCaptureRequest, ImageCapture.CaptionRaster?)
      throws -> CapturedImage = {
        try ImageCapture.render($0, request: $1, captionRaster: $2)
      },
    workerFactory: @escaping @Sendable () -> any MediaWorking
  ) {
    self.imageRenderer = imageRenderer
    self.output = output
    videoSurface = nil
    let overlay = CaptionOverlay()
    captionOverlay = overlay
    captionPresentation = CaptionPresentationMailbox(
      apply: { $0.apply(to: overlay) },
      coverIsReady: coverIsReady,
      didApply: { [invalidations = informationExecutor.invalidations] in invalidations.signal() })
    self.limits = limits
    captionBudget = CaptionBudget(limits: limits)
    videoImageBudget = try? VideoImageBudget(limits: limits)
    evidence = MediaEvidenceHistory(
      maxRecordsPerKind: limits.maxPendingMedia + limits.maxRetainedOutputFrames + 1)
    pending = PendingMedia(limits: limits)
    history = OutputHistory(
      maxFrames: limits.maxRetainedOutputFrames, maxBytes: limits.maxRetainedOutputBytes)
    self.workerFactory = workerFactory
  }

  deinit {
    #if DEBUG
      videoDiagnosticState.task?.cancel()
      videoDiagnosticState.continuation.finish()
    #endif
    informationReconciliation?.cancel()
    informationInvalidationConsumer?.cancel()
    informationObservations.cancelAll()
    mmtApplication?.finish()
    run?.worker.cancel()
    consumer?.cancel()
    selectionConsumer?.cancel()
    informationConsumer?.cancel()
    timer?.task.cancel()
    operationDeadline?.cancel()
    outputMonitor?.cancel()
    wake.signal()
  }
  var informationConversionCount: UInt64 { get async { await informationExecutor.conversions } }
  /// Opens a single-reader subscription with the current state, catalog and terminal failure.
  /// It keeps the newest 32 events and drops older ones if the reader falls behind.
  /// The session accepts up to eight concurrent subscriptions.
  public func events() -> AsyncStream<PlaybackEvent> {
    eventSubscribers.subscribe(state: state, catalog: catalog, failureReport: failureReport)
  }
  private func publishEvent(_ event: PlaybackEvent) {
    eventSubscribers.publish(event)
  }
  public var catalogSnapshot: PlaybackCatalog? { catalog }
  public var inputCapabilities: InputCapabilitySnapshot? { catalog?.capabilities }
  var pendingMediaBytes: Int { pending.bytes }
  var retainedAudioBytes: Int {
    history.samples.filter { $0.kind == .audio }.reduce(0) { $0 + $1.bytes }
  }
  public func observation() async -> PlaybackObservation {
    let token = generation
    let timeline = epoch
    let presentation = await output.observePresentation(output: .normal)
    let sanitizedAudio = await output.nonfiniteAudioSamples
    await reconcileFrozenPresentation(presentation, generation: token)
    let frozen = holdingFrozen ? await output.frozenVideo : nil
    let coherent = token == generation && timeline == epoch
    let clock = coherent ? presentation.clock : CMTime.invalid
    let displayed =
      coherent ? presentation.surfaceID.flatMap { history.displayedVideo(on: $0) } : nil
    let covered = history.samples.contains { media in
      guard media.kind == .audio, clock.isNumeric else { return false }
      let start = CMSampleBufferGetPresentationTimeStamp(media.sample)
      let end = CMTimeAdd(start, CMSampleBufferGetDuration(media.sample))
      return CMTimeCompare(start, clock) <= 0 && CMTimeCompare(clock, end) < 0
    }
    return PlaybackObservation(
      state: state, generation: generation, epoch: epoch, nativeEpoch: nativeEpoch,
      position: PlaybackTime(clock, epoch: epoch), videoFrames: deliveredVideoFrames,
      audioSamples: deliveredAudioSamples, nonfiniteAudioSamples: sanitizedAudio,
      peakPendingBytes: max(peakPendingBytes, run?.worker.events.admission.peakBytes ?? 0),
      retainedOutputBytes: history.bytes,
      peakRetainedOutputBytes: history.peakBytes,
      storage: PlaybackStorageObservation(
        pendingBytesLimit: 2 * limits.pendingBytesPerKind,
        retainedOutputBytesLimit: 2 * history.maxBytes,
        sharedVideoBytesLimit: limits.maxVideoBytes,
        peakSharedVideoBytes: videoImageBudget.map { Int($0.usage.peak_bytes) }),
      activeWorkers: activeWorkers, diagnostics: diagnosticCount, limitsReached: limitCount,
      rendererRate: presentation.rate, rendererFailed: presentation.failed,
      rawDisplayedSurfaceID: coherent ? presentation.surfaceID : nil,
      displayedSampleID: coherent ? frozen?.identity.sampleID ?? displayed?.sampleID : nil,
      observationStamp: presentation.stamp,
      videoWasDisplayed: coherent && (frozen != nil || presentation.videoWasDisplayed),
      displayedVideoPTS: coherent
        ? (frozen?.identity.pts ?? displayed.map { PlaybackTime($0.pts, epoch: epoch) })
        : nil,
      displayedVideoDuration: coherent
        ? (frozen?.identity.duration
          ?? displayed.map { PlaybackTime($0.duration, epoch: epoch) }) : nil,
      displayedWorkerGeneration: coherent
        ? (frozen?.identity.scope.generation ?? displayed?.generation) : nil,
      displayedNativeEpoch: coherent
        ? (frozen?.identity.nativeEpoch ?? displayed?.nativeEpoch) : nil,
      audioCoversClock: covered, presentationFrozen: coherent && frozen != nil,
      displayedSourceID: coherent
        ? (frozen?.identity.scope.sourceID ?? (displayed != nil ? catalog?.sourceID : nil))
        : nil,
      pendingMediaBytes: pending.bytes, retainedAudioBytes: retainedAudioBytes,
      nativeProducedAudioBuffers: nativeMetrics.producedAudioBuffers,
      nativeProducedVideoFrames: nativeMetrics.producedVideoFrames,
      nativeDiscardedVideoOffers: nativeMetrics.discardedVideoOffers,
      nativeInvalidData: nativeMetrics.invalidData,
      nativeVideoOverflows: nativeVideoOverflows,
      nativeVideoRecoveryLimits: nativeMetrics.videoRecoveryLimits,
      droppedVideoFrames: droppedVideoFrames, expiredAudioBuffers: expiredAudioBuffers,
      temporaryAudioMissingEpisodes: temporaryAudioMissingEpisodes,
      peakAudioStagingBytes: max(
        peakAudioStagingBytes, run?.worker.events.admission.peakAudioBytes ?? 0),
      peakVideoStagingBytes: max(
        peakVideoStagingBytes, run?.worker.events.admission.peakVideoBytes ?? 0),
      peakNativeAudioPacketBytes: nativeMetrics.peakAudioPacketBytes,
      peakNativeVideoPacketBytes: nativeMetrics.peakVideoPacketBytes,
      peakNativeAudioPacketCount: nativeMetrics.peakAudioPacketCount,
      peakNativeVideoPacketCount: nativeMetrics.peakVideoPacketCount,
      informationWork: await informationWorkStatistics)
  }
  private func reconcileFrozenPresentation(
    _ presentation: OutputPresentation, generation token: UInt64
  ) async {
    guard token == generation, holdingFrozen else { return }
    if captionPresentation.transitionCompleted(generation: token) {
      holdingFrozen = false
      captionPresentation.update(captionScope)
      await output.releaseFrozen()
    } else if presentation.surfaceID.flatMap({ history.displayedVideo(on: $0) })?.generation
      == token
    {
      guard token == generation else { return }
      let next = CaptionScope(generation: generation, revision: captionScope.revision &+ 1)
      if captionPresentation.transition(to: next) { captionRevision &+= 1 }
    }
  }
  public func setRate(_ value: Double) async throws {
    guard value.isFinite, (0.5...2).contains(value) else { throw PlaybackFailure.invalidValue }
    guard let catalog else { throw PlaybackFailure.invalidState }
    guard catalog.finite else { throw PlaybackFailure.unsupported }
    playbackRate = value
    configureCommercialNotifications()
    refreshIntent()
    await applyRate()
  }
  public func setVolume(_ value: Float) async throws {
    guard value.isFinite, (0...2).contains(value) else { throw PlaybackFailure.invalidValue }
    intent.update(volume: value)
    await applyVolume()
  }
  public func setMuted(_ value: Bool) async {
    intent.update(muted: value)
    await applyVolume()
  }
  public func selectAudio(
    _ selection: TrackSelection, dualMono: DualMonoSelection = .default,
    output mode: AudioOutputMode = .direct
  ) async throws {
    recordUserOperation()
    cancelCommercialSkip()
    try await applyAudioSelection(selection, dualMono: dualMono, output: mode)
  }
  private func followRouteWithAudioOutput() async {
    guard audioIntent.output == .matchingRoute,
      audioIntent.output.resolved(on: audioRoute.snapshot) != appliedAudioOutput
    else { return }
    try? await applyAudioSelection(
      audioIntent.requested, dualMono: audioIntent.dualMono, output: .matchingRoute)
  }
  private func applyAudioSelection(
    _ selection: TrackSelection, dualMono: DualMonoSelection,
    output mode: AudioOutputMode
  ) async throws {
    defer { reconcileMonitor() }
    guard let catalog, source != nil else { throw PlaybackFailure.invalidState }
    let revision = audioIntent.revision + 1
    audioIntent = try TrackSelectionIntent(
      requested: selection, dualMono: dualMono,
      revision: revision, catalog: catalog, output: mode)
    audioSelectionSnapshot = SelectionSnapshot(
      requested: selection, dualMono: dualMono, requestedRevision: revision,
      appliedRevision: audioSelectionSnapshot.appliedRevision,
      appliedTrack: audioSelectionSnapshot.appliedTrack, availability: .pending, reason: nil)
    audioPermit = nil
    commercialNotificationsSuspended = true
    configureCommercialNotifications()
    audioRevision = .max
    clearAudio()
    if startup != .running {
      anchored = false
      resetStartup()
    }
    if !hasVideoOutput { startup = .waitingForAudio }
    publishEvent(.audioSelection(audioSelectionSnapshot))
    refreshIntent()
    let token = generation
    await output.flushAudio(revision: .max)
    await applyRate()
    let position = await trackSelectionPosition()
    guard token == generation, revision == audioIntent.revision else { return }
    sendAudioSelection(in: catalog, position: position)
    wake.signal()
  }
  public func selectVideo(_ selection: TrackSelection) async throws {
    recordUserOperation()
    defer { reconcileMonitor() }
    guard let catalog, source != nil else { throw PlaybackFailure.invalidState }
    let revision = videoIntent.revision + 1
    videoIntent = try TrackSelectionIntent(
      requested: selection, dualMono: .default,
      revision: revision, catalog: catalog, kind: .video)
    videoSelectionSnapshot = SelectionSnapshot(
      requested: selection, dualMono: nil,
      requestedRevision: revision, appliedRevision: videoSelectionSnapshot.appliedRevision,
      appliedTrack: videoSelectionSnapshot.appliedTrack, availability: .pending, reason: nil)
    let token = generation
    videoPermit = nil
    videoRevision = .max
    await clearVideo()
    guard token == generation, revision == videoIntent.revision else { return }
    if !audioAccepted { startup = .waitingForMedia }
    publishEvent(.videoSelection(videoSelectionSnapshot))
    refreshIntent()
    if pipEnabled || pipPrepared { await pipBranch.reset() }
    guard token == generation, revision == videoIntent.revision else { return }
    _ = await output.flushVideo(keepingClock: true, revision: .max)
    guard token == generation, revision == videoIntent.revision else { return }
    if holdingFrozen {
      holdingFrozen = false
      captionPresentation.cancelTransition()
      captionPresentation.update(captionScope)
      await output.releaseFrozen()
    }
    await applyRate()
    let position = await trackSelectionPosition()
    guard token == generation, revision == videoIntent.revision else { return }
    run?.worker.selectVideo(
      VideoSelectionCommand(videoIntent.resolve(in: catalog, position: position)))
    wake.signal()
  }
  private func trackSelectionPosition() async -> PlaybackTime {
    if let seeking { return seeking.requested }
    if !sourceClockAnchored, source?.isLive == true {
      if let payload = source?.currentDVR {
        return PlaybackTime(payload.clock.target, epoch: epoch)
      }
      return .invalid
    }
    return PlaybackTime(await output.currentTime, epoch: epoch)
  }
  private func acceptsVideo(_ media: OwnedMedia) -> Bool {
    guard let permit = videoPermit else { return false }
    return media.videoRevision == permit.revision && media.trackID.sourceID == permit.sourceID
  }
  private func accepts(_ media: OwnedMedia) -> Bool {
    media.kind == .audio ? acceptsAudio(media) : acceptsVideo(media)
  }
  private func clearVideo() async {
    pending.removeVideo()
    evidence.removeVideo()
    history.removeVideo()
    replay.removeAll { $0.kind == .video }
    videoSupply.submittedEnd = .invalid
    await resolveCaptionGeometry(
      video: nil, at: captionPresentation.appliedCaption?.position ?? .invalid)
  }
  private func acceptsAudio(_ media: OwnedMedia) -> Bool {
    guard let permit = audioPermit else { return false }
    return media.audioRevision == permit.revision && media.trackID.sourceID == permit.sourceID
  }
  private func clearAudio() {
    currentPCMLayout = .unknown
    audioSupply.submittedEnd = .invalid
    pending.removeAudio()
    evidence.removeAudio()
    history.removeAudio()
    replay.removeAll { $0.kind == .audio }
  }
  private var hasVideoOutput: Bool {
    videoAccepted
  }
  private var hasEffectiveOutput: Bool {
    hasVideoOutput || audioAccepted
  }
  public private(set) var captionOversize = CaptionOversize.reduce
  /// Chooses whether a `.video` or `.display` caption raster over the limit is reduced
  /// or fails. `.fixed` targets must always be within the limit.
  public func setCaptionOversize(_ value: CaptionOversize) async {
    guard value != captionOversize else { return }
    captionOversize = value
    requestCaptions(at: await output.currentTime)
  }
  public func setCaptionResolution(_ value: CaptionResolution) async throws {
    if case .fixed(let target) = value, !target.isValid { throw PlaybackFailure.invalidValue }
    guard value != captionResolution else { return }
    captionResolution = value
    requestCaptions(at: await output.currentTime)
  }
  /// How HLG video reaches the normal display while the screen of the view attached
  /// with `CaptionDisplayBinding` cannot show HDR (potential EDR headroom of 1).
  public private(set) var sdrDisplayMapping = SDRDisplayMapping.system
  public private(set) var sdrDisplayMappingState = SDRDisplayMappingState.inactive
  private var displayDynamicRange = DisplayDynamicRange.unknown
  private var sdrDisplayFailure: SDRDisplayMappingUnavailable?
  private lazy var sdrDisplayConverter = SDRDisplayConverter(maxBytes: limits.maxSDRDisplayBytes)
  public func setSDRDisplayMapping(_ value: SDRDisplayMapping) async {
    guard value != sdrDisplayMapping else { return }
    sdrDisplayMapping = value
    sdrDisplayFailure = nil
    await reconcileSDRDisplay()
  }
  public private(set) var hdrCaptionBrightness = HDRCaptionBrightness.sdrWhite
  private var videoIsHLG = false
  private var appliedCaptionHDRGain: Double?
  public func setHDRCaptionBrightness(_ value: HDRCaptionBrightness) throws {
    if case .scaled(let gain) = value, !gain.isFinite || gain < 1 {
      throw PlaybackFailure.invalidValue
    }
    hdrCaptionBrightness = value
    applyCaptionHDRGain()
  }
  private func applyCaptionHDRGain() {
    var gain: Double?
    if videoIsHLG, displayDynamicRange == .hdr, case .scaled(let value) = hdrCaptionBrightness,
      value > 1
    {
      gain = value
    }
    guard gain != appliedCaptionHDRGain else { return }
    appliedCaptionHDRGain = gain
    let overlay = captionOverlay
    Task { @MainActor in overlay.setHDRGain(gain) }
  }
  /// Only mapped samples take the asynchronous enqueue, so unmapped video keeps the
  /// synchronous hand-off and its ordering.
  private func mapsForDisplay(_ sample: CMSampleBuffer) -> Bool {
    sdrDisplayMappingState == .active && SDRDisplayConverter.isHLG(sample)
  }
  /// Mapping starts when HLG video enters pending, so the pump hands over a finished
  /// frame. Waiting for each mapping in the pump stalled pending and the decoder behind
  /// it: 8K fell from 57 to about 42 displayed frames per second.
  private var displayForms: [(media: OwnedMedia, task: Task<DisplaySample?, Never>)] = []
  private static let maxPrefetchedDisplayForms = 2
  private func prefetchDisplayForm(_ media: OwnedMedia) {
    displayForms.removeAll { !pending.contains($0.media) }
    guard media.kind == .video, mapsForDisplay(media.sample),
      displayForms.count < Self.maxPrefetchedDisplayForms
    else { return }
    let converter = sdrDisplayConverter
    let sample = DisplaySample(sample: media.sample)
    displayForms.append((media, Task { try? await converter.convert(sample) }))
  }
  private func enqueueMapped(_ media: OwnedMedia) async -> EnqueueResult {
    guard let index = displayForms.firstIndex(where: { $0.media === media }) else {
      return await output.enqueueNormalVideo(
        media.sample, epoch: epoch, revision: media.videoRevision)
    }
    let task = displayForms.remove(at: index).task
    guard let mapped = await task.value else {
      return await output.enqueueNormalVideo(
        media.sample, epoch: epoch, revision: media.videoRevision)
    }
    let result = await output.enqueueVideo(
      mapped.sample, output: .normal, epoch: epoch, revision: media.videoRevision)
    if result == .backpressure, mapsForDisplay(media.sample) {
      displayForms.insert((media, Task { mapped }), at: 0)
    }
    return result
  }
  private func sdrDisplayFailed(_ reason: SDRDisplayMappingUnavailable) async {
    sdrDisplayFailure = reason
    await reconcileSDRDisplay()
  }
  /// Applies a change of choice, screen or failure. Queued video is flushed and
  /// enqueued again in the new form; paused video shows its frame again.
  private func reconcileSDRDisplay() async {
    let wanted = sdrDisplayMapping == .fixedCurve && displayDynamicRange == .sdr
    let next: SDRDisplayMappingState =
      !wanted ? .inactive : sdrDisplayFailure.map { .unavailable($0) } ?? .active
    let wasActive = sdrDisplayMappingState == .active
    sdrDisplayMappingState = next
    guard (next == .active) != wasActive else { return }
    displayForms.removeAll()
    let converter = next == .active ? sdrDisplayConverter : nil
    let token = generation
    await output.setSDRDisplayFailureHandler { [weak self] reason in
      Task { await self?.sdrDisplayFailed(reason) }
    }
    guard await output.setSDRDisplay(converter), token == generation, state != .idle,
      normalActivity == .active, !holdingFrozen
    else { return }
    let clock = await output.currentTime
    guard token == generation, clock.isNumeric else { return }
    let video = history.samples.filter { $0.kind == .video && acceptsVideo($0) }
    for media in video
    where CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(media.sample), clock) > 0
      && !replay.contains(where: { $0 === media })
    {
      replay.append(media)
    }
    replay.sort {
      CMTimeCompare(
        CMSampleBufferGetPresentationTimeStamp($0.sample),
        CMSampleBufferGetPresentationTimeStamp($1.sample)) < 0
    }
    if state == .paused,
      let shown = video.last(where: {
        CMTimeCompare(CMSampleBufferGetPresentationTimeStamp($0.sample), clock) <= 0
      })
    {
      _ = await enqueueInlineSeed(
        shown, deadline: .now + .seconds(1), isCurrent: { token == generation })
    }
    wake.signal()
  }
  public func setVideoFit(_ value: CaptionFit) async {
    guard value != videoFit else { return }
    videoFit = value
    await videoSurface?.setGeometry(mode: value)
    requestCaptions(at: await output.currentTime)
  }
  func updateCaptionDisplay(
    token: UInt64, sequence: UInt64, geometry: CaptionDisplayGeometry?,
    dynamicRange: DisplayDynamicRange = .unknown
  ) async {
    guard
      captionDisplayRegistration.publish(
        token: token, sequence: sequence, geometry: geometry, dynamicRange: dynamicRange)
    else { return }
    await synchronizeCaptionDisplay()
  }
  func synchronizeCaptionDisplay() async {
    let value = captionDisplayRegistration.snapshot
    guard value.revision > captionDisplayRevision else { return }
    captionDisplayRevision = value.revision
    if value.dynamicRange != displayDynamicRange {
      displayDynamicRange = value.dynamicRange
      applyCaptionHDRGain()
      await reconcileSDRDisplay()
    }
    guard value.geometry != captionDisplayGeometry else { return }
    captionDisplayGeometry = value.geometry
    requestCaptions(at: await output.currentTime)
  }
  private func resolveCaptionGeometry(
    video: CaptionVideoGeometry?, at position: PlaybackTime,
    identity: PresentationIdentity? = nil
  ) async {
    let value = CaptionResolutionResolver.resolve(
      resolution: captionResolution, fit: videoFit, video: video,
      display: captionDisplayGeometry, oversize: captionOversize)
    guard value != resolvedCaptionGeometry else { return }
    let rasterChanged = value.raster != resolvedCaptionGeometry.raster
    resolvedCaptionGeometry = value
    if rasterChanged {
      normalCaptionGeometryRevision &+= 1
      captionPresentation.revise(captionScope)
      captionResults = captionResults.mapValues { result in
        let old = result.key
        let state: CaptionDisplayState
        let failure: CaptionFailure?
        switch value {
        case .failed(let reason):
          state = old.visible ? .failed : .hidden
          failure = reason
        default:
          state = old.visible ? .pending : .hidden
          failure = nil
        }
        let key = CaptionRequestKey(
          source: old.source, observation: old.observation, scope: captionScope,
          epoch: old.epoch,
          component: old.component, plane: old.plane, output: .normal,
          selectionRevision: old.selectionRevision, renderRevision: old.renderRevision,
          fontRevision: old.fontRevision, documentSerial: old.documentSerial,
          visible: old.visible,
          documentState: state, documentEnd: old.documentEnd,
          managementRevision: old.managementRevision, nativeEpoch: old.nativeEpoch)
        return CaptionRenderResult(
          key: key, document: result.document, image: nil, position: position,
          state: state,
          failure: failure)
      }
      let scope = captionScope
      await captionCoordinator.setGeometry(value.raster)
      guard scope == captionScope else { return }
    }
    guard value == resolvedCaptionGeometry else { return }
    guard normalActivity == .active else { return }
    captionPresentation.presentPlanes(
      Array(captionResults.values), at: position, scope: captionScope, identity: identity,
      frozen: holdingFrozen, geometry: readyCaptionGeometry)
  }
  private var readyCaptionGeometry: ResolvedCaptionGeometry? {
    if case .ready(let value) = resolvedCaptionGeometry { return value }
    return nil
  }
  private func refreshPiPConfiguration() async {
    guard pipEnabled, let catalog else { return }
    await pipBranch.recover(
      scope: PresentationScope(
        sourceID: catalog.sourceID, generation: generation, epoch: epoch),
      captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
      videoRevision: videoRevision,
      position: await output.currentTime, force: true,
      stationary: state != .playing && state != .buffering)
  }
  public func setCaptionSettings(_ value: CaptionSettings, for plane: CaptionPlane) async throws {
    guard value.isValid else { throw PlaybackFailure.invalidValue }
    guard value != (captionSettings[plane] ?? CaptionSettings()) else { return }
    let oldContentSettings = captionSettings[plane] ?? CaptionSettings()
    if oldContentSettings.component != value.component
      || oldContentSettings.language != value.language
    {
      captionSelectionRevisions[plane, default: 0] &+= 1
    }
    captionSettings[plane] = value
    captionRevision &+= 1
    let scope = captionScope
    captionPresentation.revise(scope)
    let revisions = await captionCoordinator.setSettings(value, plane: plane)
    if pipEnabled { await refreshPiPConfiguration() }
    guard scope == captionScope else { return }
    if normalActivity == .active, !holdingFrozen, let catalog {
      let component = value.selectedComponent(in: catalog, plane: plane)
      let key = CaptionRequestKey(
        source: catalog.sourceID, observation: catalog.observation, scope: scope,
        epoch: epoch, component: component, plane: plane, output: .normal,
        selectionRevision: revisions.selection, renderRevision: revisions.render,
        fontRevision: revisions.font, documentSerial: 0, visible: value.visible)
      let position = PlaybackTime(await output.currentTime, epoch: epoch)
      guard scope == captionScope else { return }
      captionResults[plane] = CaptionRenderResult(
        key: key, document: nil, image: nil, position: position,
        state: value.visible ? .pending : .hidden, failure: nil)
      captionPresentation.presentPlanes(
        Array(captionResults.values), at: position, scope: scope,
        identity: captionPresentation.appliedCaption?.identity,
        geometry: readyCaptionGeometry)
    } else if !holdingFrozen {
      captionPresentation.clear(scope: scope)
    }
    let visible = [CaptionPlane.caption, .superimpose].contains {
      captionSettings[$0]?.visible ?? true
    }
    captionPresentation.setVisible(visible)
    requestCaptions(at: await output.currentTime)
  }
  public func setCaptionsVisible(_ value: Bool) async {
    for plane in [CaptionPlane.caption, .superimpose] {
      var settings = captionSettings[plane] ?? CaptionSettings()
      settings.visible = value
      try? await setCaptionSettings(settings, for: plane)
    }
    captionPresentation.setVisible(value)
  }
  var captionDecodeCount: UInt64 { captions?.stats.fed ?? 0 }
  var peakRetainedOutputBytes: Int { history.peakBytes }

  // Each successor joins the entire retirement chain before opening input.
  private func beginOperation(
    _ state: PlaybackState, presentation: OperationPresentation = .clear
  ) -> (UInt64, Task<Void, Never>) {
    recordingSeekRate = nil
    changingOperation = true
    generation &+= 1
    epoch &+= 1
    changingOperation = false
    Task { [pipBranch, generation] in
      await pipBranch.invalidate(
        beforeGeneration: generation, preservingDisplayed: presentation == .preserveFrozen)
    }
    let previous = run
    broadcastControl.disable()
    run = nil
    previous?.worker.cancel()
    consumer?.cancel()
    consumer = nil
    selectionConsumer?.cancel()
    selectionConsumer = nil
    informationConsumer?.cancel()
    informationConsumer = nil
    videoPermit = nil
    videoRevision = .max
    videoSelectionSnapshot = SelectionSnapshot(
      requested: videoIntent.requested, dualMono: nil,
      requestedRevision: videoIntent.revision,
      appliedRevision: videoSelectionSnapshot.appliedRevision,
      appliedTrack: nil, availability: .pending, reason: nil)
    audioPermit = nil
    audioRevision = .max
    audioSelectionSnapshot = SelectionSnapshot(
      requested: audioIntent.requested,
      dualMono: audioIntent.dualMono, requestedRevision: audioIntent.revision,
      appliedRevision: audioSelectionSnapshot.appliedRevision,
      appliedTrack: nil, availability: .pending, reason: nil)
    stopMonitor()
    operationDeadline?.cancel()
    operationDeadline = nil
    wake.signal()
    preparing?.resume(throwing: PlaybackFailure.cancelled)
    preparing = nil
    dvrPreparationPending = false
    seeking?.completion?.resume(throwing: PlaybackFailure.cancelled)
    seeking = nil
    decodedSeekStart = nil
    completingSeek?.resume(throwing: PlaybackFailure.cancelled)
    completingSeek = nil
    pumpFinished.signal()
    pending.clear()
    evidence.clear()
    history.clear()
    currentPCMLayout = .unknown
    replay.removeAll()
    outputRecovering = false
    captions = nil
    captionContentProjector.reset()
    captionContentSession.reset()
    if livePhase != .suspended || state != .paused { pausedCaptionContent = nil }
    captionResults.removeAll()
    Task { [captionCoordinator, token = generation] in
      await captionCoordinator.invalidate(beforeGeneration: token)
    }
    captionClockRequest = nil
    captionRevision &+= 1
    if presentation == .clear {
      presentationFreeze?.cancel()
      presentationFreeze = nil
      holdingFrozen = false
      captionPresentation.update(captionScope)
    }
    anchored = false
    sourceClockAnchored = false
    startup = .waitingForMedia
    nativeEpoch = nil
    inputEnded = false
    audioSupply = TrackSupply()
    videoSupply = TrackSupply()
    pipSubmittedEnd = .invalid
    terminalFailure = nil
    terminalDiagnostic = nil
    terminalWorker = nil
    audioSupply.submittedEnd = .invalid
    videoSupply.submittedEnd = .invalid
    setState(state)
    let earlier = retirement
    let joined = Task { [weak self] in
      await earlier?.value
      if let previous {
        await previous.worker.join()
        await self?.joined(previous.generation)
      }
    }
    retirement = joined
    return (generation, joined)
  }
  private func joined(_ generation: UInt64) {
    activeGenerations.remove(generation)
    activeWorkers = activeGenerations.count
  }
  private func sendAudioSelection(in catalog: PlaybackCatalog, position: PlaybackTime) {
    let command = audioIntent.resolve(in: catalog, position: position, route: audioRoute.snapshot)
    appliedAudioOutput = command.output
    run?.worker.selectAudio(command)
  }
  private func noteVideoDecoded(_ media: OwnedMedia) {
    observedVideoDecode = .delivered
    guard media.videoSoftwareDecoded, !reportedUltraHDSoftwareDecode,
      let image = CMSampleBufferGetImageBuffer(media.sample),
      CVPixelBufferGetHeight(image) > 2160
    else { return }
    reportedUltraHDSoftwareDecode = true
    report(
      PlaybackDiagnostic(
        code: Int32(KIRINO_UNSUPPORTED.rawValue), recoverable: true,
        cause: .ultraHDSoftwareDecode(
          width: CVPixelBufferGetWidth(image), height: CVPixelBufferGetHeight(image)),
        origin: .workerStep))
  }
  private func resetStatistics() {
    deliveredVideoFrames = 0
    deliveredAudioSamples = 0
    peakPendingBytes = 0
    peakAudioStagingBytes = 0
    peakVideoStagingBytes = 0
    nativeMetrics = WorkerMetrics()
    nativeVideoOverflows = 0
    droppedVideoFrames = 0
    expiredAudioBuffers = 0
    temporaryAudioMissingEpisodes = 0
  }

  public func prepare(
    _ source: PlaybackSourceContext, service: PlaybackServiceSelector = .automatic
  )
    async throws
    -> PlaybackCatalog
  {
    recordUserOperation()
    guard service.isValid else { throw PlaybackFailure.invalidValue }
    let prepared = try PreparedSource(
      source, service: service, capacity: limits.inputBufferBytes,
      connectionTimeout: Double(limits.maxPrepareMilliseconds) / 1000,
      readStallRecoveryDelay: .milliseconds(Int64(limits.maxRecoveryMilliseconds)) / 2)
    return try await prepare(prepared, service: service)
  }

  public private(set) var dvrSession: DVRSession?
  public func prepare(
    _ source: PlaybackSourceContext, buffering: PlaybackBufferConfiguration,
    resourceLimits: DVRResourceLimits = .init(), service: PlaybackServiceSelector = .automatic
  )
    async throws -> PlaybackCatalog
  {
    recordUserOperation()
    guard service.isValid else { throw PlaybackFailure.invalidValue }
    let configuration = DVRConfiguration(buffers: buffering, resourceLimits: resourceLimits)
    if case .http(let request) = source.source, request.kind == .recording,
      buffering.pastBufferBytes > 0
    {
      _ = try configuration.nativeLimits()
    } else {
      _ = try configuration.native
    }
    if case .http(let request) = source.source, request.kind == .live, buffering.pastBufferBytes > 0
    {
      let queueBytes = max(
        limits.inputBufferBytes, DVRResourceLimits.liveQueueBytes(for: resourceLimits.maxTotalBytes)
      )
      let input = try LiveInputSession(
        request: request,
        configuration: .init(
          forDVR: configuration,
          inputBufferBytes: limits.inputBufferBytes, liveReaderBytes: queueBytes,
          dvrIngressBytes: queueBytes),
        connectionTimeout: Double(limits.maxPrepareMilliseconds) / 1000)
      let owner = try DVRSession(configuration: configuration)
      let prepared = try PreparedSource(
        sharedLive: input, service: service, bufferingRequired: true)
      do {
        return try await prepare(prepared, service: service, dvr: (owner, input))
      } catch {
        if dvrSession === owner {
          dvrSession = nil
          _ = await owner.cancel()
        }
        throw error
      }
    }
    return try await prepare(
      PreparedSource(
        source, service: service,
        capacity: limits.inputBufferBytes, buffering: configuration,
        connectionTimeout: Double(limits.maxPrepareMilliseconds) / 1000,
        readStallRecoveryDelay: .milliseconds(Int64(limits.maxRecoveryMilliseconds)) / 2),
      service: service)
  }

  public func prepare(_ input: LiveInputSession, service: PlaybackServiceSelector = .automatic)
    async throws -> PlaybackCatalog
  {
    recordUserOperation()
    guard service.isValid else { throw PlaybackFailure.invalidValue }
    return try await prepare(PreparedSource(sharedLive: input, service: service), service: service)
  }

  private func prepare(
    _ prepared: PreparedSource, service: PlaybackServiceSelector,
    dvr: (owner: DVRSession, input: LiveInputSession)? = nil
  ) async throws -> PlaybackCatalog {
    #if DEBUG
      finishVideoDiagnostics(.sourceReplaced)
    #endif
    endCommercialSkipForSourceChange()
    if commercialDetector == nil { prepared.disableCommercialSkip() }
    let previousSource = source
    let previousDVR = dvrSession
    dvrSession = dvr?.owner
    advanceSourceIncarnation()
    let oldPiPBinding = pipBinding
    liveReconnect?.task.cancel()
    liveReconnect = nil
    livePause = nil
    monitorOutput()
    let (token, joined) = beginOperation(.preparing)
    dvrPreparationPending = dvr != nil
    self.source = prepared
    commandIntent = .paused
    livePhase = prepared.isLive ? .connected : nil
    self.service = service
    sourceEpochFloor = epoch
    receivedInformation = nil
    frozenInformation = nil
    frozenService = nil
    frozenProgram = nil
    catalog = nil
    observedVideoDecode = nil
    reportedUltraHDSoftwareDecode = false
    audioRevision = 0
    audioIntent = .automatic
    videoIntent = .automaticVideo
    videoSelectionSnapshot = .initialVideo
    videoPermit = nil
    videoRevision = 0
    audioSelectionSnapshot = .initial
    audioPermit = nil
    resetStatistics()
    guard token == generation else { throw PlaybackFailure.cancelled }
    if let oldPiPBinding { await disconnectPictureInPicture(binding: oldPiPBinding) }
    guard token == generation else { throw PlaybackFailure.cancelled }
    await output.setRouteBlocked(audioRoute.blocksOutput, revision: audioRouteGateRevision)
    await applyRate()
    await joined.value
    await previousSource?.shutdown()
    if let previousDVR { _ = await previousDVR.cancel() }
    guard token == generation else { throw PlaybackFailure.cancelled }
    await output.flushAudio(revision: audioRevision)
    let flushed = await output.flush(at: .zero, epoch: epoch)
    guard token == generation else { throw PlaybackFailure.cancelled }
    guard flushed else {
      fail(.failed(code: -1))
      throw PlaybackFailure.failed(code: -1)
    }
    return try await withTaskCancellationHandler {
      do {
        try Task.checkCancellation()
        async let capture: Void = prepareDVRCapture(dvr, generation: token)
        let result: PlaybackCatalog = try await withCheckedThrowingContinuation { completion in
          preparing = completion
          launch(
            source: prepared, purpose: .prepare, service: service,
            generation: token, seek: nil)
        }
        await capture
        await awaitHeadOrigin(of: prepared, generation: token)
        try Task.checkCancellation()
        guard token == generation, source === prepared else { throw PlaybackFailure.cancelled }
        if let failure = failureReport?.failure { throw failure }
        return result
      } catch  where Task.isCancelled {
        await cancelOperation(token)
        throw PlaybackFailure.cancelled
      }
    } onCancel: { [weak self] in
      Task { await self?.cancelOperation(token) }
    }
  }

  private func prepareDVRCapture(
    _ dvr: (owner: DVRSession, input: LiveInputSession)?,
    generation token: UInt64
  ) async {
    guard let dvr, token == generation, !Task.isCancelled else { return }
    do {
      try await dvr.owner.start(dvr.input)
    } catch {
      guard token == generation, !Task.isCancelled, let completion = preparing else { return }
      preparing = nil
      await stop()
      completion.resume(throwing: error)
      return
    }
    guard token == generation else { return }
    dvrPreparationPending = false
    completePrepareIfReady()
  }

  /// An MMT recording's origin comes from its first audio and video samples,
  /// which the worker reaches shortly after the catalog. A seek carries the
  /// origin to its worker only once it exists, so prepare waits for it,
  /// within a bound, before returning.
  private func awaitHeadOrigin(of prepared: PreparedSource, generation token: UInt64) async {
    guard !prepared.isLive, catalog?.finite == true else { return }
    let deadline = ContinuousClock.now + .seconds(2)
    while token == generation, source === prepared, failureReport == nil,
      ContinuousClock.now < deadline
    {
      if let p = informationPublication() {
        guard p.format.inner == .mmt else { return }
        if p.recordingStart.mediaOrigin != nil || p.recordingStart.state == .unavailable { return }
      }
      do { try await Task.sleep(for: .milliseconds(20)) } catch { return }
    }
  }

  public func presentedDVRSourcePosition() async throws -> DVRPresentedSourcePosition {
    let token = generation
    let (receipt, proof) = await presentedReceipt()
    guard token == generation, receipt.unavailable == nil, let identity = receipt.identity,
      let proof, let reception = source?.receptionScope,
      identity.scope.sourceID == catalog?.sourceID
    else {
      throw PlaybackFailure.dvr(
        .rejected(DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .resolve, stage: .resolve))
    }
    do {
      return try proof.dvrPosition(
        scope: reception, at: receipt.position,
        mmtTimelineOrigin: informationPublication()?.mmtTimelineOrigin)
    } catch let failure as DVRFailure { throw PlaybackFailure.dvr(failure) }
  }
  public func enterDVR(_ dvr: DVRSession) async throws -> DVRSnapshot {
    recordUserOperation()
    dvrPlaybackMode = .history
    return try await enterDVRImpl(dvr)
  }
  #if DEBUG
    enum DVREntryCheckpoint: Sendable { case paused, prepared, committed }
    private var entryCheckpoint: (@Sendable (DVREntryCheckpoint) async -> Void)?
    func observeDVREntry(_ observer: (@Sendable (DVREntryCheckpoint) async -> Void)?) {
      entryCheckpoint = observer
    }
  #endif
  private func enterDVRImpl(_ dvr: DVRSession) async throws -> DVRSnapshot {
    let operation = userOperationRevision
    let incarnation = sourceIncarnation
    let originalSource = source
    let originalIntent = commandIntent
    retireMMTApplication()
    do {
      _ = try await dvr.resolvePresentedPosition(presentedDVRSourcePosition())
      guard operation == userOperationRevision, !Task.isCancelled else {
        throw PlaybackFailure.cancelled
      }
      await pauseLive()
      guard operation == userOperationRevision, incarnation == sourceIncarnation,
        source === originalSource, !Task.isCancelled
      else { throw PlaybackFailure.cancelled }
      commandIntent = .paused
      let frozenGeneration = generation
      #if DEBUG
        if let entryCheckpoint { await entryCheckpoint(.paused) }
      #endif
      let frozen = try await presentedDVRSourcePosition()
      let position = try await dvr.resolvePresentedPosition(frozen)
      guard operation == userOperationRevision, generation == frozenGeneration, !Task.isCancelled
      else { throw PlaybackFailure.cancelled }
      let ticket = try await dvr.prepareEntry(at: position, retaining: originalSource)
      defer { ticket.abortIfPrepared() }
      #if DEBUG
        if let entryCheckpoint { await entryCheckpoint(.prepared) }
      #endif
      guard operation == userOperationRevision, generation == frozenGeneration,
        incarnation == sourceIncarnation, source === originalSource, !Task.isCancelled
      else { throw PlaybackFailure.cancelled }
      let committed = try ticket.commit()
      source = committed.source
      #if DEBUG
        if let entryCheckpoint { await entryCheckpoint(.committed) }
      #endif
      await dvr.completeEntry(committed.receipt)
      return committed.snapshot
    } catch {
      var failure = entryFailure(error).with(status: await dvr.status())
      if operation == userOperationRevision, incarnation == sourceIncarnation,
        source === originalSource
      {
        commandIntent = originalIntent
        if originalIntent == .playing, livePhase == .suspended {
          let restoring = Task { [weak self] in
            guard let self else { return }
            try await self.restoreEntryPlayback(operation: operation, incarnation: incarnation)
          }
          let deadline = Task { [limits] in
            try? await Task.sleep(for: .milliseconds(Int(limits.maxRecoveryMilliseconds)))
            if !Task.isCancelled { restoring.cancel() }
          }
          do { try await restoring.value } catch {
            let restoration = entryFailure(error)
            failure = DVRFailure(
              context: .init(
                operation: failure.context.operation, stage: failure.context.stage,
                cause: failure.context.cause, status: failure.context.status,
                resource: failure.context.resource,
                restorationFailure: .init(
                  cause: restoration.context.cause, stage: .returnToLive, status: await dvr.status()
                )))
          }
          deadline.cancel()
        }
      }
      throw PlaybackFailure.dvr(failure)
    }
  }
  private func restoreEntryPlayback(operation: UInt64, incarnation: UInt64) async throws {
    guard operation == userOperationRevision, incarnation == sourceIncarnation,
      commandIntent == .playing
    else { return }
    try await reconnectLive()
  }
  private func entryFailure(_ error: Error) -> DVRFailure {
    if let failure = error as? DVRFailure { return failure }
    if case PlaybackFailure.dvr(let failure) = error { return failure }
    if error is CancellationError || (error as? PlaybackFailure) == .cancelled {
      return .cancelled(operation: .entry, stage: .entryPrepare)
    }
    if case PlaybackFailure.failed(let code) = error {
      return .init(
        context: .init(
          operation: .entry, stage: .returnToLive, cause: .native(status: code, reason: nil)))
    }
    return .precondition(.unavailable, operation: .entry, stage: .entryPrepare)
  }
  public func playDVR(_ dvr: DVRSession, at position: DVRPosition) async throws -> DVRSeekResult {
    recordUserOperation()
    if case .followingLive = dvrPlaybackMode { dvrPlaybackMode = .history }
    return try await playDVRImpl(dvr, at: position)
  }
  private func playDVRImpl(_ dvr: DVRSession, at position: DVRPosition) async throws
    -> DVRSeekResult
  {
    let operation = userOperationRevision
    retireMMTApplication()
    let payload: DVRPlaybackSource
    do { payload = try await dvr.playbackSource(at: position) } catch let failure as DVRFailure {
      throw PlaybackFailure.dvr(failure)
    }
    guard operation == userOperationRevision, !Task.isCancelled else {
      throw PlaybackFailure.cancelled
    }
    _ = informationPublication()
    if source?.isLive == true { await pauseLive() }
    guard operation == userOperationRevision, !Task.isCancelled else {
      throw PlaybackFailure.cancelled
    }
    source = PreparedSource(dvr: payload, retaining: source)
    if let serviceID = payload.clock.tsServiceID { service = .ts(serviceID: serviceID) }
    commandIntent = .playing
    try await reconnectLive(purpose: .dvrPlayback)
    let token = generation
    func checkOperation() throws {
      guard operation == userOperationRevision, token == generation, !Task.isCancelled else {
        throw PlaybackFailure.cancelled
      }
    }
    let deadline = ContinuousClock.now + .milliseconds(Int(limits.maxPrepareMilliseconds))
    while ContinuousClock.now < deadline {
      try checkOperation()
      await captureFirstDVRPresentation()
      try checkOperation()
      if let first = dvrFirstPresented, first.generation == token {
        let presentationEpoch = epoch
        let resolved: Result<DVRPosition, DVRFailure>
        do {
          let proof = try first.proof.dvrPosition(
            scope: payload.reception, at: first.snapshot.position,
            mmtTimelineOrigin: payload.clock.mmtTimelineOrigin)
          resolved = .success(try await dvr.resolvePresentedPosition(proof))
        } catch let failure as DVRFailure { resolved = .failure(failure) }
        try checkOperation()
        guard presentationEpoch == epoch else { continue }
        return DVRSeekResult(
          requested: position, accessPoint: payload.accessPoint,
          actual: try resolved.mapError(PlaybackFailure.dvr).get(),
          presentationEpoch: presentationEpoch)
      }
      if let terminalFailure { throw terminalFailure }
      try await Task.sleep(for: .milliseconds(5))
    }
    throw PlaybackFailure.dvr(
      .rejected(
        DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive))
  }
  public func seekDVR(to position: DVRPosition) async throws -> DVRSeekResult {
    guard let payload = source?.currentDVR else { throw PlaybackFailure.invalidState }
    return try await playDVR(payload.owner, at: position)
  }
  @discardableResult
  public func returnToLive(mode: DVRReturnMode = .immediate) async throws -> DVRReturnResult {
    let rate: Double
    do { rate = try mode.validatedRate() } catch let failure as DVRFailure {
      throw PlaybackFailure.dvr(failure)
    }
    recordUserOperation()
    let id = UUID()
    let operation = userOperationRevision
    let previousMode = dvrPlaybackMode
    dvrReturnID = id
    var requested: DVRPosition?
    publishDVRReturn(id, mode: mode, phase: .starting)
    do {
      if mode == .preserveDelay {
        return try await preserveDVRDelay(id, operation: operation)
      }
      if mode == .immediate {
        guard source?.currentDVR != nil || livePhase == .suspended else {
          guard source?.isLive == true else { throw PlaybackFailure.invalidState }
          finishDVRReturn(id, mode: mode, requested: nil, actual: nil)
          return DVRReturnResult(mode: mode, requested: nil, actual: nil, reason: .alreadyLive)
        }
        requested = try? await currentDVRPosition()
        await pauseLive()
        try checkDVRReturn(id, operation: operation)
        commandIntent = .playing
        try await reconnectLive()
        try checkDVRReturn(id, operation: operation)
        finishDVRReturn(id, mode: mode, requested: requested, actual: nil)
        return DVRReturnResult(mode: mode, requested: requested, actual: nil, reason: .jumped)
      }
      if source?.currentDVR == nil {
        guard let owner = await source?.associatedDVR() else {
          throw DVRFailure.rejected(
            DVRReason(KIRINO_DVR_DISABLED), operation: .returnToLive, stage: .returnToLive)
        }
        _ = try await enterDVRImpl(owner)
        try checkDVRReturn(id, operation: operation)
      }
      guard let initial = source?.currentDVR else {
        throw DVRFailure.precondition(.unavailable, operation: .returnToLive, stage: .returnToLive)
      }
      var window = KirinoDVRWindowResult()
      try checkDVRResult(
        kirino_dvr_window(initial.scope.handle, &window), operation: .returnToLive,
        stage: .returnToLive)
      if window.state == KIRINO_DVR_SEALED {
        let status = await initial.owner.status()
        try checkDVRReturn(id, operation: operation)
        throw DVRFailure.rejected(
          DVRReason(window.reason), operation: .returnToLive,
          stage: .returnToLive,
          status: status.dvrID == initial.requested.native.dvr_id ? status : nil)
      }
      guard audioIntent.requested != .disabled || videoIntent.requested != .disabled else {
        throw DVRFailure.rejected(
          DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive
        )
      }
      if state == .paused {
        let position = try await initial.owner.resolvePresentedPosition(
          presentedDVRSourcePosition())
        _ = try await playDVRImpl(initial.owner, at: position)
        try checkDVRReturn(id, operation: operation)
      }
      guard let payload = source?.currentDVR, hasEffectiveOutput else {
        throw DVRFailure.rejected(
          DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive
        )
      }
      let token = generation
      let inputEpoch = nativeEpoch
      let audioRevision = audioSelectionSnapshot.appliedRevision
      let videoRevision = videoSelectionSnapshot.appliedRevision
      var selection = KirinoDVRPlaybackSelection()
      selection.scope = payload.requested.native
      let video = catalog?.tracks.first(where: { $0.id == videoSelectionSnapshot.appliedTrack })
      let audio = catalog?.tracks.first(where: { $0.id == audioSelectionSnapshot.appliedTrack })
      if payload.requested.isTLV {
        // The history index has its own track identities; select by kind.
        selection.has_video = video != nil
        selection.has_audio = audio != nil
      } else {
        if let pid = video?.transport.tsInformation?.pid {
          selection.has_video = true
          selection.video_pid = pid
        }
        if let pid = audio?.transport.tsInformation?.pid {
          selection.has_audio = true
          selection.audio_pid = pid
        }
      }
      requested = try await currentDVRPosition()
      dvrTemporaryRate = rate
      dvrPlaybackMode = .catchingUp(id, rate)
      var outputEpoch = epoch
      var recoveryDeadline: ContinuousClock.Instant?
      refreshIntent()
      await applyRate()
      while true {
        try checkDVRReturn(id, operation: operation)
        guard token == generation,
          audioRevision == audioSelectionSnapshot.appliedRevision,
          videoRevision == videoSelectionSnapshot.appliedRevision
        else { throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive) }
        guard nativeEpoch == inputEpoch else {
          throw DVRFailure.rejected(
            DVRReason(KIRINO_DVR_TIMELINE_BOUNDARY), operation: .returnToLive, stage: .returnToLive)
        }
        if outputEpoch != epoch {
          outputEpoch = epoch
          recoveryDeadline = .now + .milliseconds(Int(limits.maxRecoveryMilliseconds))
        }
        if outputRecovering {
          guard let recoveryDeadline, ContinuousClock.now < recoveryDeadline else {
            throw DVRFailure.rejected(
              DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive,
              stage: .returnToLive)
          }
          try await Task.sleep(for: .milliseconds(10))
          continue
        }
        if let terminalFailure { throw terminalFailure }
        let observedEpoch = epoch
        let (receipt, _) = await presentedReceipt()
        try checkDVRReturn(id, operation: operation)
        if observedEpoch != epoch || outputRecovering {
          try await Task.sleep(for: .milliseconds(10))
          continue
        }
        guard let current = dvrPosition(receipt, payload: payload), !receipt.frozen else {
          if let recoveryDeadline, ContinuousClock.now < recoveryDeadline {
            try await Task.sleep(for: .milliseconds(10))
            continue
          }
          throw DVRFailure.rejected(
            DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive,
            stage: .returnToLive)
        }
        recoveryDeadline = nil
        var edge = KirinoDVREdgeResult()
        let tolerance = DVRReturnPolicy.tolerance(
          videoDuration: selection.has_video ? receipt.identity?.duration.cmTime : nil)
        var at = current.time.native
        at.epoch = 0
        try checkDVRResult(
          kirino_dvr_complete_catch_up(
            payload.scope.handle, &selection, at,
            KirinoTime(value: tolerance, timescale: 90000, epoch: 0, valid: true), &edge, nil),
          operation: .returnToLive, stage: .returnToLive)
        let waitingForEdge =
          edge.reason == KIRINO_DVR_POSITION_UNAVAILABLE
          && edge.gap.valid && edge.gap.value < 0
        guard edge.reason == KIRINO_DVR_AVAILABLE || waitingForEdge else {
          let status = await payload.owner.status()
          try checkDVRReturn(id, operation: operation)
          throw DVRFailure.rejected(
            DVRReason(edge.reason), operation: .returnToLive,
            stage: .returnToLive,
            status: status.dvrID == payload.requested.native.dvr_id ? status : nil)
        }
        publishDVRReturn(
          id, mode: mode, phase: .catchingUp, requested: requested,
          current: current, edge: DVRPosition(edge.edge), gap: max(0, edge.gap.value))
        if edge.completed {
          finishDVRReturn(id, mode: mode, requested: requested, actual: current)
          await applyRate()
          return DVRReturnResult(
            mode: mode, requested: requested, actual: current, reason: .caughtUp)
        }
        try await Task.sleep(for: .milliseconds(10))
      }
    } catch {
      let failure: DVRFailure
      if error is CancellationError {
        failure = .cancelled(operation: .returnToLive, stage: .returnToLive)
      } else if let value = error as? DVRFailure {
        failure = value
      } else if case .dvr(let value) = error as? PlaybackFailure {
        failure = value
      } else if error as? PlaybackFailure == .cancelled {
        failure = .cancelled(operation: .returnToLive, stage: .returnToLive)
      } else {
        failure = .init(
          context: .init(operation: .returnToLive, stage: .returnToLive, cause: .input(.ioError)))
      }
      if dvrReturnID == id {
        dvrTemporaryRate = nil
        dvrReturnID = nil
        dvrPlaybackMode = previousMode
        dvrReturnGate = nil
        refreshIntent()
        publishDVRReturn(
          id, mode: mode, phase: failure.kind == .cancelled ? .cancelled : .failed,
          requested: requested, failure: failure)
        await applyRate()
      }
      throw PlaybackFailure.dvr(failure)
    }
  }
  #if DEBUG
    enum DVRReturnCheckpoint: Sendable { case prepared, committed }
    private var returnCheckpoint: (@Sendable (DVRReturnCheckpoint) async -> Void)?
    func observeDVRReturn(_ observer: (@Sendable (DVRReturnCheckpoint) async -> Void)?) {
      returnCheckpoint = observer
    }
  #endif
  private func preserveDVRDelay(_ id: UUID, operation: UInt64) async throws -> DVRReturnResult {
    let mode = DVRReturnMode.preserveDelay
    guard let initial = source?.currentDVR else {
      guard source?.isLive == true else { throw PlaybackFailure.invalidState }
      finishDVRReturn(id, mode: mode, requested: nil, actual: nil)
      return DVRReturnResult(mode: mode, requested: nil, actual: nil, reason: .alreadyLive)
    }
    if case .followingLive = dvrPlaybackMode {
      finishDVRReturn(id, mode: mode, requested: nil, actual: nil)
      return DVRReturnResult(mode: mode, requested: nil, actual: nil, reason: .alreadyLive)
    }
    let delayed: Bool
    if case .delayedLive = dvrPlaybackMode { delayed = true } else { delayed = false }
    let gate = DVRReturnCommitGate()
    dvrReturnGate = gate
    return try await withTaskCancellationHandler {
      if !delayed {
        let status = await initial.owner.status()
        try checkDVRReturn(id, operation: operation)
        if status.window == .sealed {
          throw DVRFailure.rejected(
            status.reason, operation: .returnToLive, stage: .returnToLive, status: status)
        }
        guard status.lifecycle == .receiving, status.captureActive, !status.inputFinished else {
          throw DVRFailure.precondition(
            .notReceiving, operation: .returnToLive, stage: .returnToLive, status: status)
        }
      }
      guard audioIntent.requested != .disabled || videoIntent.requested != .disabled,
        !outputRecovering
      else {
        throw DVRFailure.rejected(
          DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive
        )
      }
      if state == .paused {
        let proof = try await presentedDVRSourcePosition()
        let position = try await initial.owner.resolvePresentedPosition(proof)
        try checkDVRReturn(id, operation: operation)
        _ = try await playDVRImpl(initial.owner, at: position)
        try checkDVRReturn(id, operation: operation)
      }
      guard let payload = source?.currentDVR, hasEffectiveOutput, !outputRecovering else {
        throw DVRFailure.rejected(
          DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive
        )
      }
      let position = try await currentDVRPosition()
      try checkDVRReturn(id, operation: operation)
      #if DEBUG
        if let returnCheckpoint { await returnCheckpoint(.prepared) }
      #endif
      try checkDVRReturn(id, operation: operation)
      if !delayed {
        try await payload.owner.resumeRollingPreservingDelay(
          expectedScope: payload.scope,
          expectedDVRID: payload.requested.native.dvr_id, expectedReception: payload.reception,
          gate: gate)
      } else {
        try gate.commit {}
      }
      #if DEBUG
        if let returnCheckpoint { await returnCheckpoint(.committed) }
      #endif
      guard dvrReturnID == id, operation == userOperationRevision else {
        throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive)
      }
      playbackRate = 1
      finishDVRReturn(id, mode: mode, requested: position, actual: position)
      await applyRate()
      return DVRReturnResult(
        mode: mode, requested: position, actual: position, reason: .delayPreserved)
    } onCancel: {
      gate.invalidate()
    }
  }
  private func checkDVRReturn(_ id: UUID, operation: UInt64) throws {
    guard dvrReturnID == id, operation == userOperationRevision, !Task.isCancelled else {
      throw DVRFailure.cancelled(operation: .returnToLive, stage: .returnToLive)
    }
  }
  private func dvrPosition(_ receipt: PresentationSnapshot, payload: DVRPlaybackSource)
    -> DVRPosition?
  {
    guard receipt.unavailable == nil, let identity = receipt.identity,
      identity.scope.generation == generation, identity.scope.epoch == epoch,
      identity.scope.sourceID == payload.scope.identity.id,
      let time = receipt.position, time.valid
    else { return nil }
    return payload.requested.at(time.cmTime)
  }
  private func currentDVRPosition() async throws -> DVRPosition {
    guard let payload = source?.currentDVR,
      let position = dvrPosition(await presentedReceipt().0, payload: payload)
    else {
      throw DVRFailure.rejected(
        DVRReason(KIRINO_DVR_POSITION_UNAVAILABLE), operation: .returnToLive, stage: .returnToLive)
    }
    return position
  }
  private func publishDVRReturn(
    _ id: UUID, mode: DVRReturnMode, phase: DVRReturnProgress.Phase,
    requested: DVRPosition? = nil, current: DVRPosition? = nil, edge: DVRPosition? = nil,
    gap: Int64? = nil, failure: DVRFailure? = nil
  ) {
    let progress = DVRReturnProgress(
      operationID: id, mode: mode, phase: phase,
      requested: requested, current: current, edge: edge,
      sourceGap: gap.map {
        PlaybackTime(value: $0, timescale: 90000, epoch: edge?.time.epoch ?? 0)
      },
      effectiveRate: intent.rate, failure: failure)
    dvrReturnProgress = progress
    dvrReturnNotices.publish(progress)
  }
  private func finishDVRReturn(
    _ id: UUID, mode: DVRReturnMode, requested: DVRPosition?, actual: DVRPosition?
  ) {
    guard dvrReturnID == id else { return }
    dvrTemporaryRate = nil
    dvrReturnID = nil
    dvrReturnGate = nil
    dvrPlaybackMode = mode == .preserveDelay && actual != nil ? .delayedLive : .followingLive
    refreshIntent()
    publishDVRReturn(id, mode: mode, phase: .completed, requested: requested, current: actual)
  }
  private func captureFirstDVRPresentation() async {
    guard source?.isDVR == true, dvrFirstPresented == nil else { return }
    let token = generation
    let presentationEpoch = epoch
    let (receipt, proof) = await presentedReceipt()
    guard token == generation, presentationEpoch == epoch, dvrFirstPresented == nil,
      !receipt.frozen, receipt.unavailable == nil, let proof, let identity = receipt.identity,
      identity.scope.generation == token, identity.scope.epoch == presentationEpoch,
      identity.scope.sourceID == catalog?.sourceID
    else { return }
    dvrFirstPresented = (token, receipt, proof)
  }

  private var enabledSeekKind: PlaybackTrack.Kind? {
    if videoIntent.requested != .disabled,
      catalog?.tracks.contains(where: { $0.kind == .video }) == true
    {
      return .video
    }
    if audioIntent.requested != .disabled,
      catalog?.tracks.contains(where: { $0.kind == .audio }) == true
    {
      return .audio
    }
    return nil
  }
  private var recordingSeekKind: PlaybackTrack.Kind? {
    if videoSelectionSnapshot.availability == .available, videoSelectionSnapshot.appliedTrack != nil
    {
      return .video
    }
    if audioSelectionSnapshot.availability == .available, audioSelectionSnapshot.appliedTrack != nil
    {
      return .audio
    }
    return seeking != nil || state == .ended ? enabledSeekKind : nil
  }
  private var currentRecordingSeekInformation: NativeInformationPublication? {
    receivedInformation?.generation == generation ? receivedInformation : nil
  }
  private func recordingSeekContext(
    information info: NativeInformationPublication?,
    reusing query: PositionEvidenceQuery? = nil
  ) -> ApproximateSeekContext {
    let kind = recordingSeekKind
    let selection = kind == .video ? videoSelectionSnapshot : audioSelectionSnapshot
    let track =
      selection.appliedTrack
      ?? ((seeking != nil || state == .ended) ? catalog?.tracks.first { $0.kind == kind }?.id : nil)
    let observation =
      info?.stamp.observation ?? recordingSeekRate?.scope.observation ?? catalog?.observation
    // MMT has no TS service ID; its seek rate is reported for service 0.
    let service: UInt16? =
      if catalog?.mmtService == true { 0 } else {
        catalog?.tsServiceID.flatMap { $0 != 0 ? $0 : nil }
      }
    let scope: RecordingSeekScope? =
      if let track, let observation, let service {
        RecordingSeekScope(
          observation: observation, nativeEpoch: nativeEpoch ?? 0,
          serviceID: service, track: track,
          mediaRevision: kind == .video ? videoRevision : audioRevision, generation: generation)
      } else { nil }
    let anchor: MediaSourceStamp?
    if let query, query.clock == positionClock, query.kind == kind {
      anchor = query.stamp
    } else {
      anchor = kind.flatMap { evidence.sourceStamp(at: positionClock.cmTime, kind: $0) }
    }
    return ApproximateSeekContext(
      scope: scope, state: state, seekInFlight: seeking != nil,
      capabilities: info?.capabilities ?? catalog?.capabilities,
      origin: info?.recordingStart ?? source?.recordingStart ?? .unobserved,
      anchor: anchor, rate: recordingSeekRate)
  }
  public func seek(toElapsed requested: PlaybackTime, mode: RecordingSeekMode = .approximate)
    async throws -> SeekResult
  {
    switch mode {
    case .approximate:
      _ = informationPublication()
      let info = currentRecordingSeekInformation
      let plan = try ApproximateSeekPlanner.plan(
        toElapsed: requested, context: recordingSeekContext(information: info))
      var cache: RecordingCacheTarget?
      if catalog?.capabilities.buffering == .active, plan.scope.serviceID != 0,
        let origin = continuousRecordingOrigin(info)
      {
        let media = CMTimeAdd(origin.cmTime, requested.cmTime)
        if media.isNumeric, media.value >= 0 {
          cache = RecordingCacheTarget(
            mediaTime: PlaybackTime(media, epoch: 0), serviceID: plan.scope.serviceID)
        }
      }
      return try await performSeek(
        .byteOffset(plan.physicalOffset, cache: cache), requested: requested)
    case .exact:
      return try await seekExactly(toElapsed: requested)
    }
  }

  private func seekExactly(
    toElapsed requested: PlaybackTime, preservingCommercialSkip: Bool = false
  ) async throws -> SeekResult {
    guard source != nil, catalog != nil else { throw PlaybackFailure.invalidState }
    guard requested.valid, requested.timescale > 0, requested.value >= 0, requested.epoch == 0
    else { throw PlaybackFailure.invalidValue }
    guard let origin = continuousRecordingOrigin(informationPublication()) else {
      throw PlaybackFailure.unsupported
    }
    let media = CMTimeAdd(origin.cmTime, requested.cmTime)
    guard media.isNumeric else { throw PlaybackFailure.invalidValue }
    if catalog?.mmtService == true {
      guard catalog?.seekable == true else { throw PlaybackFailure.unsupported }
      let target = PlaybackTime(media, epoch: 0)
      let start = try ApproximateSeekPlanner.estimatedStart(
        toElapsed: requested,
        backoff: PlaybackTime(value: limits.mmtSeekBackoffMilliseconds, timescale: 1000, epoch: 0),
        context: recordingSeekContext(information: currentRecordingSeekInformation))
      let landed = try await performSeek(
        .estimatedMediaTime(
          target,
          byteOffset: start.offset, readAllowance: start.readAllowance),
        requested: requested, preservingCommercialSkip: preservingCommercialSkip)
      guard let retry = try lateMMTLandingRetry(landed, requested: requested) else { return landed }
      return try await performSeek(
        .estimatedMediaTime(
          target,
          byteOffset: retry.offset, readAllowance: retry.readAllowance),
        requested: requested, preservingCommercialSkip: preservingCommercialSkip)
    }
    return try await performSeek(
      .mediaTime(PlaybackTime(media, epoch: 0)),
      requested: requested, preservingCommercialSkip: preservingCommercialSkip)
  }
  /// A byte-rate estimate is off by however much the rate varies, so a landing
  /// well after the time starts again that much earlier, from the new position.
  private func lateMMTLandingRetry(_ landed: SeekResult, requested: PlaybackTime) throws
    -> (offset: UInt64, readAllowance: UInt64)?
  {
    guard let elapsed = landed.actual.elapsed, elapsed.valid else { return nil }
    let late = CMTimeSubtract(elapsed.cmTime, requested.cmTime)
    guard
      CMTimeCompare(late, CMTime(value: limits.mmtSeekRetryLatenessMilliseconds, timescale: 1000))
        > 0
    else { return nil }
    let backoff = CMTimeAdd(
      late, CMTime(value: max(limits.mmtSeekBackoffMilliseconds, 0), timescale: 1000))
    return try? ApproximateSeekPlanner.estimatedStart(
      toElapsed: requested, backoff: PlaybackTime(backoff, epoch: 0),
      context: recordingSeekContext(information: currentRecordingSeekInformation))
  }
  /// The media time of elapsed zero, or nil on a discontinuous timeline.
  private func continuousRecordingOrigin(_ info: NativeInformationPublication?) -> PlaybackTime? {
    let time = info?.capabilities?.recordingTime ?? catalog?.capabilities.recordingTime
    guard time?.mediaTimelineDiscontinuous != true else { return nil }
    return info?.recordingStart.mediaOrigin ?? source?.recordingStart.mediaOrigin
      ?? catalog?.capabilities.recordingTime.flatMap { $0.originObserved ? $0.observedStart : nil }
  }
  /// A landing at a time whose byte is already known: decoding starts 1 s of
  /// bytes before it and trims to the time, with no time lookup. Video at a
  /// byte is later than audio at that byte, which the 1 s covers.
  func seekCommercialLanding(
    toElapsed requested: PlaybackTime, fromKnownByte byte: UInt64, bytesPerSecond: Double
  ) async throws -> SeekResult {
    guard source != nil, catalog != nil else { throw PlaybackFailure.invalidState }
    guard requested.valid, requested.timescale > 0, requested.value >= 0, requested.epoch == 0,
      bytesPerSecond.isFinite, bytesPerSecond > 0, bytesPerSecond < 1e12
    else { throw PlaybackFailure.invalidValue }
    guard let origin = continuousRecordingOrigin(informationPublication()) else {
      throw PlaybackFailure.unsupported
    }
    let media = CMTimeAdd(origin.cmTime, requested.cmTime)
    guard media.isNumeric else { throw PlaybackFailure.invalidValue }
    let oneSecond = UInt64(bytesPerSecond.rounded(.up))
    return try await performSeek(
      .estimatedMediaTime(
        PlaybackTime(media, epoch: 0),
        byteOffset: byte > oneSecond ? byte - oneSecond : 0, readAllowance: oneSecond * 2),
      requested: requested, preservingCommercialSkip: true)
  }
  public func setCommercialSkip(_ configuration: CommercialSkipConfiguration) throws {
    commercialSkipConfiguration = try configuration.validated()
    configureCommercialNotifications()
  }
  private func configureCommercialNotifications() {
    commercialDetector?.configureNotifications(
      enabled: commercialSkipConfiguration.notifyBreakStarts && playbackRate == 1
        && !commercialNotificationsSuspended,
      generation: generation)
  }
  private func publishCommercialBreaks(at position: CMTime) {
    guard commercialSkipConfiguration.notifyBreakStarts, state == .playing,
      playbackRate == 1, intent.rate == 1, anchored, position.isNumeric,
      catalog?.capabilities.commercialSkip == .available, catalog?.tsServiceID != nil,
      audioSelectionSnapshot.availability == .available, audioRevision != .max,
      let nativeEpoch, let detector = commercialDetector
    else { return }
    let us = CMTimeConvertScale(position, timescale: 1_000_000, method: .roundTowardZero).value
    for value in detector.takeBreaks(
      at: us, generation: generation, nativeEpoch: nativeEpoch,
      audioRevision: audioRevision)
    {
      publishEvent(.commercialSkip(.breakSuspected(value)))
    }
  }
  /// Skips the commercial break playing now. Throws `unsupported` when the
  /// source cannot be walked and `invalidState` while a skip is running.
  public func skipCommercial() async throws -> CommercialSkipResult {
    guard commercialDetector != nil, let catalog, source != nil,
      catalog.capabilities.commercialSkip == .available,
      audioSelectionSnapshot.appliedTrack != nil
    else { throw PlaybackFailure.unsupported }
    guard commercialSkipPhase == .idle else { throw PlaybackFailure.invalidState }
    guard seeking == nil,
      state == .ready || state == .playing || state == .paused || state == .buffering
    else {
      throw PlaybackFailure.invalidState
    }
    let token = generation
    let incarnation = sourceIncarnation
    let wasPlaying = state == .playing || state == .buffering
    let position = await self.position()
    #if DEBUG
      if let hook = commercialSkipAfterPosition { await hook() }
    #endif
    guard commercialSkipPhase == .idle else { throw PlaybackFailure.invalidState }
    // The press was overtaken while the position was read. A landing must
    // not replace a seek or a pause that came after it.
    guard token == generation, incarnation == sourceIncarnation, seeking == nil,
      state == .ready || state == .playing || state == .paused || state == .buffering,
      !wasPlaying || state == .playing || state == .buffering
    else { throw PlaybackFailure.cancelled }
    guard position.mediaTime.valid, position.mediaTime.timescale > 0,
      let detector = commercialDetector
    else {
      throw PlaybackFailure.invalidState
    }
    let positionUS = CommercialSkipLanding.microseconds(position.mediaTime)
    let undoOffset = position.bytePosition.flatMap { byte in
      position.seekCapabilities.byteFraction == .available && byte.basis != .endOfInput
        && byte.offset < (byte.length ?? 0) ? byte.offset : nil
    }
    let captured = CommercialSkipOrigin(
      time: PlaybackTime(position.mediaTime.cmTime, epoch: 0), byteOffset: undoOffset)
    let origin =
      commercialSkipUndo.flatMap { undo in
        let distance = positionUS - CommercialSkipLanding.microseconds(undo.end)
        return (0..<60_000_000).contains(distance) ? undo.origin : nil
      } ?? captured
    let anchors = detector.anchors(before: positionUS)
    if anchors.isEmpty {
      guard state == .playing || state == .buffering else {
        let result = CommercialSkipResult(
          outcome: .noBreakFound, origin: origin.time, target: nil, canUndo: false)
        publishEvent(.commercialSkip(.started(automatic: false)))
        publishEvent(.commercialSkip(.finished(result)))
        return result
      }
      commercialSkipPhase = .waiting(
        origin: origin, trigger: .manual,
        deadline: PlaybackTime(
          CMTimeAdd(position.mediaTime.cmTime, CMTime(value: 20, timescale: 1)), epoch: 0))
    } else {
      commercialSkipPhase = .walking(origin: origin, trigger: .manual)
    }
    commercialSkipIdentity &+= 1
    let identity = commercialSkipIdentity
    return await withCheckedContinuation { completion in
      commercialSkipCompletion = completion
      publishEvent(.commercialSkip(.started(automatic: false)))
      if anchors.isEmpty {
        commercialSkipWaiter = Task { [weak self] in await self?.waitForCommercialSilence(identity)
        }
      } else {
        commercialSkipWaiter = Task { [weak self] in
          await self?.walkCommercialBreak(identity, anchors: anchors, positionUS: positionUS)
        }
      }
    }
  }
  /// Returns to the physical byte position captured before the last successful skip.
  public func undoCommercialSkip() async throws {
    guard commercialSkipPhase == .idle, seeking == nil,
      let offset = commercialSkipUndo?.origin.byteOffset
    else {
      throw PlaybackFailure.invalidState
    }
    guard let length = catalog?.capabilities.byteLength, offset < length else {
      throw PlaybackFailure.unsupported
    }
    let result = try await performSeek(
      .byteOffset(offset), requested: .invalid, preservingCommercialSkip: true)
    if result.actual.generation == generation { commercialSkipUndo = nil }
  }
  private func waitForCommercialSilence(_ identity: UInt64) async {
    guard let detector = commercialDetector else { return }
    while !Task.isCancelled {
      guard commercialSkipIdentity == identity,
        case .waiting(let origin, let trigger, let deadline) = commercialSkipPhase
      else { return }
      let now = await position()
      guard commercialSkipIdentity == identity, case .waiting = commercialSkipPhase else { return }
      if state == .ended || state == .failed {
        finishCommercialSkip(.noBreakFound, target: nil)
        return
      }
      if now.mediaTime.valid {
        let positionUS = CommercialSkipLanding.microseconds(now.mediaTime)
        let anchors = detector.anchors(before: positionUS)
        if !anchors.isEmpty {
          commercialSkipPhase = .walking(origin: origin, trigger: trigger)
          await walkCommercialBreak(identity, anchors: anchors, positionUS: positionUS)
          return
        }
        if CMTimeCompare(now.mediaTime.cmTime, deadline.cmTime) >= 0 {
          finishCommercialSkip(.noBreakFound, target: nil)
          return
        }
      }
      try? await Task.sleep(for: .milliseconds(100))
    }
  }
  private func commercialWalkParameters(anchors: [Int64], positionUS: Int64) -> CommercialSkipWalk
    .Parameters?
  {
    guard let catalog, let source, let length = catalog.capabilities.byteLength, length > 0,
      let serviceID = catalog.tsServiceID, serviceID != 0,
      let track = audioSelectionSnapshot.appliedTrack,
      let pid = catalog.tracks.first(where: { $0.id == track })?.transport.tsInformation?.pid,
      let origin = continuousRecordingOrigin(informationPublication())
    else { return nil }
    let seconds = Double(positionUS) / 1e6 - origin.cmTime.seconds
    guard
      let estimate = ApproximateSeekPlanner.byteEstimate(
        atElapsed: seconds,
        context: recordingSeekContext(information: currentRecordingSeekInformation))
    else { return nil }
    let effort: KirinoCommercialSearchEffort
    switch commercialSkipConfiguration.searchEffort {
    case .economical: effort = KIRINO_COMMERCIAL_SEARCH_ECONOMICAL
    case .thorough: effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH
    case .automatic:
      if case .file = source.source {
        effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH
      } else {
        effort = KIRINO_COMMERCIAL_SEARCH_ECONOMICAL
      }
    }
    return .init(
      anchors: anchors, positionUS: positionUS,
      positionByte: estimate.byte,
      bytesPerSecond: estimate.bytesPerSecond, sourceLength: length, serviceID: serviceID,
      audioPID: pid,
      effort: effort,
      probeWindowMS: UInt32((commercialSkipConfiguration.probeWindowSeconds * 1000).rounded()))
  }
  private func walkCommercialBreak(_ identity: UInt64, anchors: [Int64], positionUS: Int64) async {
    guard commercialSkipIdentity == identity, case .walking = commercialSkipPhase else { return }
    guard let parameters = commercialWalkParameters(anchors: anchors, positionUS: positionUS),
      let source,
      let reader = CommercialProbeReader(source: source.source, length: parameters.sourceLength)
    else {
      finishCommercialSkip(.noBreakFound, target: nil)
      return
    }
    #if DEBUG
      lastCommercialWalkEffort = parameters.effort
    #endif
    commercialSkipReader = reader
    let walk = await CommercialSkipWalk.run(parameters, reader: reader)
    reader.close()
    guard commercialSkipIdentity == identity, case .walking(let origin, _) = commercialSkipPhase
    else { return }
    commercialSkipReader = nil
    #if DEBUG
      if let hook = commercialSkipAfterWalk { await hook() }
      guard commercialSkipIdentity == identity, case .walking = commercialSkipPhase else { return }
    #endif
    switch walk.reason {
    case KIRINO_WALK_SOURCE_CHANGED:
      finishCommercialSkip(.sourceChanged, target: nil)
      return
    case KIRINO_WALK_CANCELLED:
      finishCommercialSkip(.cancelled, target: nil)
      return
    default: break
    }
    let pressed = PlaybackTime(value: positionUS, timescale: 1_000_000, epoch: 0)
    guard let target = CommercialSkipLanding.target(walk: walk, position: pressed) else {
      finishCommercialSkip(.noBreakFound, target: nil)
      return
    }
    // Playback may have reached the target during the walk. Never seek back.
    let now = await position()
    guard commercialSkipIdentity == identity, case .walking = commercialSkipPhase else { return }
    if now.mediaTime.valid, CMTimeCompare(now.mediaTime.cmTime, target.cmTime) >= 0 {
      finishCommercialSkip(.passed, target: nil)
      return
    }
    guard let mediaOrigin = continuousRecordingOrigin(informationPublication()) else {
      finishCommercialSkip(.noBreakFound, target: nil)
      return
    }
    commercialSkipPhase = .seeking(origin: origin, target: target)
    let elapsed = PlaybackTime(
      CMTimeMaximum(CMTimeSubtract(target.cmTime, mediaOrigin.cmTime), .zero), epoch: 0)
    do {
      if walk.has_end_byte, catalog?.capabilities.byteSeek == .available {
        _ = try await seekCommercialLanding(
          toElapsed: elapsed, fromKnownByte: walk.end_byte,
          bytesPerSecond: parameters.bytesPerSecond)
      } else {
        _ = try await seekExactly(toElapsed: elapsed, preservingCommercialSkip: true)
      }
    } catch {
      guard commercialSkipIdentity == identity else { return }
      let cancelled = (error as? PlaybackFailure) == .cancelled
      finishCommercialSkip(cancelled ? .cancelled : .skipped(reason: .readFailed), target: nil)
      return
    }
    guard commercialSkipIdentity == identity else { return }
    commercialSkipUndo = CommercialSkipUndo(origin: origin, end: target)
    finishCommercialSkip(.skipped(reason: Self.landingReason(walk.reason)), target: target)
  }
  private static func landingReason(_ reason: KirinoCommercialWalkReason)
    -> CommercialSkipResult.Reason
  {
    switch reason {
    case KIRINO_WALK_BUDGET_EXHAUSTED: .budgetExhausted
    case KIRINO_WALK_READ_FAILED: .readFailed
    case KIRINO_WALK_SOURCE_ENDED: .sourceEnded
    default: .gridEnded
    }
  }
  private func finishCommercialSkip(_ outcome: CommercialSkipResult.Outcome, target: PlaybackTime?)
  {
    guard let origin = commercialSkipPhase.origin else { return }
    let result = CommercialSkipResult(
      outcome: outcome, origin: origin.time, target: target,
      canUndo: target != nil && commercialSkipUndo?.origin.byteOffset != nil)
    commercialSkipPhase = .idle
    commercialSkipIdentity &+= 1
    commercialSkipReader = nil
    commercialSkipWaiter?.cancel()
    commercialSkipWaiter = nil
    publishEvent(.commercialSkip(.finished(result)))
    commercialSkipCompletion?.resume(returning: result)
    commercialSkipCompletion = nil
  }
  /// A walk or wait in progress reports `cancelled` and leaves the position.
  private func cancelCommercialSkip() {
    switch commercialSkipPhase {
    case .waiting, .walking:
      commercialSkipReader?.cancel()
      finishCommercialSkip(.cancelled, target: nil)
    case .idle, .seeking: break
    }
  }
  /// An accepted viewer seek ends any skip in progress, including its landing,
  /// and ends undo. A rejected seek does not reach this.
  private func commercialSkipUserSeek() {
    switch commercialSkipPhase {
    case .waiting, .walking: cancelCommercialSkip()
    case .seeking: finishCommercialSkip(.cancelled, target: nil)
    case .idle: break
    }
    commercialSkipUndo = nil
  }
  private func endCommercialSkipForSourceChange() {
    cancelCommercialSkip()
    commercialSkipUndo = nil
  }
  /// A change of source, service, audio track, or timeline: nothing the
  /// detector held applies, and a skip in progress cannot finish.
  private func resetCommercialDetection() {
    commercialDetector?.reset()
    cancelCommercialSkip()
  }
  public func seek(toByteFraction fraction: Double) async throws -> ByteSeekResult {
    guard fraction.isFinite, fraction >= 0, fraction <= 1 else {
      throw PlaybackFailure.invalidValue
    }
    guard let caps = catalog?.capabilities, caps.finite, caps.byteSeek == .available,
      let length = caps.byteLength
    else { throw PlaybackFailure.unsupported }
    let offset = try byteSeekOffset(fraction: fraction, length: length)
    let result = try await performSeek(
      .byteOffset(offset), requested: .invalid, endOfInput: fraction == 1)
    return ByteSeekResult(
      requestedFraction: fraction, requestedOffset: offset, actual: result.actual)
  }
  private func performSeek(
    _ target: RecordingSeekTarget, requested: PlaybackTime, endOfInput: Bool = false,
    preservingCommercialSkip: Bool = false
  ) async throws -> SeekResult {
    recordUserOperation()
    guard let source, let catalog else { throw PlaybackFailure.invalidState }
    guard catalog.finite else { throw PlaybackFailure.unsupported }
    switch target {
    case .mediaTime: guard catalog.seekable else { throw PlaybackFailure.unsupported }
    case .byteOffset:
      guard catalog.capabilities.byteSeek == .available else { throw PlaybackFailure.unsupported }
    case .estimatedMediaTime:
      guard catalog.seekable, catalog.capabilities.byteSeek == .available else {
        throw PlaybackFailure.unsupported
      }
    }
    guard enabledSeekKind != nil else { throw PlaybackFailure.unsupported }
    let media: PlaybackTime? =
      switch target {
      case .mediaTime(let media), .estimatedMediaTime(let media, _, _): media
      case .byteOffset: nil
      }
    if let media {
      guard media.valid, media.value >= 0 else { throw PlaybackFailure.invalidValue }
      if let range = catalog.capabilities.knownTimeRange,
        CMTimeCompare(media.cmTime, range.start.cmTime) < 0
          || CMTimeCompare(media.cmTime, range.end.cmTime) >= 0
      {
        throw PlaybackFailure.invalidValue
      }
    }
    guard
      state == .ready || state == .playing || state == .paused || state == .buffering
        || state == .ended
        || seeking != nil
    else {
      throw PlaybackFailure.invalidState
    }
    let resume = seeking?.resume ?? (state == .playing || state == .buffering)
    let range = seeking?.range ?? catalog.capabilities.knownTimeRange
    let hasVideo = seeking?.hasVideo ?? hasVideoOutput
    let selected = service
    if !preservingCommercialSkip { commercialSkipUserSeek() }
    commercialDetector?.beginRange()
    let (token, joined) = try await beginPreservingPresentationOperation(
      .preparing,
      seek: Seeking(requested: requested, resume: resume, range: range, hasVideo: hasVideo))
    guard token == generation else { throw PlaybackFailure.cancelled }
    resetStatistics()
    guard token == generation else { throw PlaybackFailure.cancelled }
    await applyRate()
    await joined.value
    guard token == generation else { throw PlaybackFailure.cancelled }
    let position = await output.currentTime
    guard token == generation else { throw PlaybackFailure.cancelled }
    let flushed = await output.beginEpoch(
      at: position, epoch: epoch, preservingFrozen: holdingFrozen)
    guard token == generation else { throw PlaybackFailure.cancelled }
    guard flushed else {
      fail(.failed(code: -1))
      throw PlaybackFailure.failed(code: -1)
    }
    if endOfInput {
      do {
        let opened = try await source.open(purpose: .recordingSeek)
        opened.driver.cancel()
        await opened.driver.join()
        guard token == generation else { throw PlaybackFailure.cancelled }
        guard !Task.isCancelled else {
          await cancelOperation(token)
          throw PlaybackFailure.cancelled
        }
        seeking = nil
        setState(.ended)
        publishPosition()
        return SeekResult(requested: requested, actual: positionTracker.current)
      } catch {
        if token == generation && state != .idle {
          fail(error as? PlaybackFailure ?? .sourceChanged)
        }
        throw error
      }
    }
    return try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation { completion in
          seeking?.completion = completion
          launch(
            source: source, purpose: .recordingSeek, service: selected,
            generation: token, seek: target)
        }
      }, onCancel: { [weak self] in Task { await self?.cancelOperation(token) } })
  }

  private func launch(
    source: PreparedSource, purpose: OpenPurpose, service: PlaybackServiceSelector,
    generation: UInt64,
    seek: RecordingSeekTarget?
  ) {
    guard let videoImageBudget else {
      fail(.failed(code: Int32(KIRINO_NO_MEMORY.rawValue)))
      return
    }
    let current = workerFactory()
    current.configureCaptionBudget(captionBudget)
    current.configureCommercialDetector(commercialDetector)
    commercialNotificationsSuspended = false
    if purpose == .prepare {
      resetCommercialDetection()
      commercialTrack = nil
    } else {
      commercialDetector?.beginRange()
    }
    configureCommercialNotifications()
    current.configureVideoBudget(videoImageBudget)
    current.configureBroadcast(broadcastControl.begin(broadcastRequest))
    current.configureMMTApplication(mmtApplication?.reception)
    current.events.admission.accept(
      generation: generation, epoch: nil, audio: audioRevision, video: videoRevision)
    current.events.admission.setNormalActive(normalActivity == .active)
    current.events.admission.configurePiP(
      enabled: pipEnabled, ready: pipReady, leadFrames: pipLeadFrames)
    current.events.admission.setRefilling(state == .buffering)
    run = Run(worker: current, generation: generation)
    activeGenerations.insert(generation)
    activeWorkers = activeGenerations.count
    let gate = wake
    if let mailbox = current.information {
      informationConsumer = Task { [weak self] in
        for await _ in mailbox.changes {
          guard !Task.isCancelled else { return }
          await self?.publishInformationNotice()
        }
      }
    }
    selectionConsumer = Task { [weak self] in
      for await event in current.events.selections {
        _ = await self?.receive(event)
        current.events.selections.acknowledge()
      }
    }
    consumer = Task { [weak self] in
      for await event in current.events {
        while !Task.isCancelled {
          let stamp = gate.stamp
          guard let accepted = await self?.receive(event) else {
            current.cancel()
            return
          }
          if accepted {
            current.events.acknowledge()
            break
          }
          await gate.wait(after: stamp)
        }
        if Task.isCancelled {
          current.cancel()
          return
        }
      }
      await current.join()
      await self?.joined(generation)
    }
    current.start(
      source: source, purpose: purpose, service: service, generation: generation,
      seek: seek)
    let milliseconds: UInt32
    if seek == nil {
      milliseconds = limits.maxPrepareMilliseconds
    } else if case .estimatedMediaTime = seek {
      // The trim decodes forward from before the time, further than a lookup.
      milliseconds = limits.maxPrepareMilliseconds
    } else if case .http(let request) = source.source, request.kind == .recording {
      milliseconds = limits.maxPrepareMilliseconds
    } else {
      milliseconds = limits.maxRecoveryMilliseconds
    }
    operationDeadline = Task { [weak self] in
      try? await Task.sleep(for: .milliseconds(milliseconds))
      guard !Task.isCancelled else { return }
      await self?.expireOperation(generation)
    }
  }
  private func expireOperation(_ token: UInt64) {
    guard token == generation, state == .preparing else { return }
    fail(.limit)
  }
  private func cancelOperation(_ token: UInt64) async {
    guard token == generation else { return }
    await stop()
  }

  public func play() async throws {
    recordUserOperation()
    commandIntent = .playing
    guard !audioInterruption.blocksOutput, !audioRoute.blocksOutput else { return }
    try await playPlayback()
  }
  private func playPlayback() async throws {
    if source?.isLive == true {
      if let pause = livePause { await pause.task.value }
      guard commandIntent == .playing else { throw PlaybackFailure.cancelled }
      if let reconnect = liveReconnect { return try await reconnect.task.value }
      if livePhase == .connected, state == .playing { return }
      if livePhase != .connected {
        let id = UUID()
        let task = Task { try await reconnectLive() }
        liveReconnect = (id, task)
        defer { if liveReconnect?.id == id { liveReconnect = nil } }
        return try await withTaskCancellationHandler(
          operation: { try await task.value },
          onCancel: { task.cancel() })
      }
    }
    if seeking != nil {
      seeking?.resume = true
      return
    }
    guard state == .ready || state == .paused else { throw PlaybackFailure.invalidState }
    let token = generation
    let incarnation = sourceIncarnation
    let operation = userOperationRevision
    if pipEnabled, let catalog {
      await pipBranch.recover(
        scope: PresentationScope(
          sourceID: catalog.sourceID, generation: generation, epoch: epoch),
        captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
        videoRevision: videoRevision,
        position: await output.currentTime)
    }
    guard token == generation, incarnation == sourceIncarnation,
      operation == userOperationRevision,
      commandIntent == .playing, !audioInterruption.blocksOutput, !audioRoute.blocksOutput
    else { throw PlaybackFailure.cancelled }
    setState(.playing)
    if anchored { await applyRate() }
    reconcileMonitor()
    _ = await pump()
    wake.signal()
  }
  public func pause() async {
    recordUserOperation()
    commandIntent = .paused
    await pausePlayback()
  }
  private func pausePlayback() async {
    cancelCommercialSkip()
    if source?.isLive == true {
      retireMMTApplication()
      if let pause = livePause { return await pause.task.value }
      let id = UUID()
      let task = Task { await pauseLive() }
      livePause = (id, task)
      await task.value
      if livePause?.id == id { livePause = nil }
      return
    }
    if seeking != nil {
      seeking?.resume = false
      return
    }
    guard state == .playing || state == .buffering else { return }
    setState(.paused)
    await applyRate()
  }
  public func stop() async {
    #if DEBUG
      finishVideoDiagnostics(.stopped)
    #endif
    recordUserOperation()
    cancelCommercialSkip()
    let previousSource = source
    let previousDVR = dvrSession
    dvrSession = nil
    advanceSourceIncarnation()
    let oldPiPBinding = pipBinding
    commandIntent = .stopped
    livePhase = nil
    liveReconnect?.task.cancel()
    liveReconnect = nil
    livePause = nil
    let (token, joined) = beginOperation(.idle)
    source = nil
    receivedInformation = nil
    frozenInformation = nil
    frozenService = nil
    frozenProgram = nil
    catalog = nil
    audioIntent = .automatic
    videoIntent = .automaticVideo
    videoSelectionSnapshot = .initialVideo
    videoPermit = nil
    videoRevision = 0
    audioSelectionSnapshot = .initial
    guard token == generation else { return }
    if let oldPiPBinding { await disconnectPictureInPicture(binding: oldPiPBinding) }
    guard token == generation else { return }
    await output.setRouteBlocked(audioRoute.blocksOutput, revision: audioRouteGateRevision)
    await applyRate()
    await joined.value
    await previousSource?.shutdown()
    if let previousDVR { _ = await previousDVR.cancel() }
    guard token == generation else { return }
    await output.flush(at: .zero, epoch: epoch)
    await informationExecutor.reset()
  }

  private func beginPreservingPresentationOperation(
    _ state: PlaybackState, seek: Seeking? = nil
  ) async throws -> (UInt64, Task<Void, Never>) {
    guard let source else { throw PlaybackFailure.cancelled }
    let releasePrevious =
      holdingFrozen && captionPresentation.transitionCompleted(generation: generation)
    if releasePrevious {
      holdingFrozen = false
      captionPresentation.update(captionScope)
    }
    if !holdingFrozen, presentationFreeze == nil {
      frozenInformation = informationPublication()
      frozenService = catalog?.serviceID
      frozenProgram = nil
      let scope = PresentationScope(
        sourceID: catalog?.sourceID ?? source.sourceID, generation: generation, epoch: epoch)
      let candidates = history.samples + pending.videoCandidates
      let captions = captionPresentation
      let captionScope = captionScope
      let output = output
      let maxBytes = limits.maxMediaBytes
      presentationFreeze = Task { @OutputActor in
        guard !Task.isCancelled else { return }
        if releasePrevious { output.releaseFrozen() }
        _ = await output.freezeDisplayed(
          scope: scope, candidates: candidates, captions: captions,
          captionScope: captionScope, maxBytes: maxBytes)
      }
    }
    captionPresentation.cancelTransition()
    let (token, joined) = beginOperation(state, presentation: .preserveFrozen)
    seeking = seek
    await applyRate()
    await presentationFreeze?.value
    guard token == generation else { throw PlaybackFailure.cancelled }
    presentationFreeze = nil
    let frozen = await output.frozenVideo
    guard token == generation else { throw PlaybackFailure.cancelled }
    holdingFrozen = frozen != nil
    if let video = frozen {
      history.reserveFrozenVideo(bytes: video.bytes)
      switch video.presentation {
      case .available(let frame):
        let shown = await output.displayForm(DisplaySample(sample: frame.sample))
        guard token == generation else { throw PlaybackFailure.cancelled }
        captionPresentation.restoreFrozen(
          FrozenCoverFrame(sample: shown.sample), caption: frame.caption,
          scope: captionScope)
      case .unavailable:
        let shown = await output.displayForm(DisplaySample(sample: video.sample))
        guard token == generation else { throw PlaybackFailure.cancelled }
        captionPresentation.holdFrozen(
          FrozenCoverFrame(sample: shown.sample), scope: video.captionScope)
      }
    } else {
      captionPresentation.update(captionScope)
    }
    return (token, joined)
  }

  private func pauseLive() async {
    guard let source, source.isLive else { return }
    retireMMTApplication()
    if livePhase == .suspended {
      await retirement?.value
      return
    }
    let contentGeneration = generation
    let content = await captionContent()
    guard contentGeneration == generation else { return }
    pausedCaptionContent = FrozenCaptionContent(
      timeline: captions, catalog: catalog, snapshot: content)
    if pipEnabled { await pipBranch.freeze() }
    guard contentGeneration == generation else { return }
    let pipHasFrozen = await pipBranch.hasFrozen
    guard contentGeneration == generation else { return }
    await output.markPictureInPictureFrozen(pipHasFrozen)
    guard contentGeneration == generation else { return }
    livePhase = .suspended
    guard let (token, joined) = try? await beginPreservingPresentationOperation(.paused) else {
      return
    }
    guard token == generation else { return }
    await applyRate()
    let position = await output.currentTime
    guard token == generation else { return }
    _ = await output.beginEpoch(
      at: position.isNumeric ? position : .zero, epoch: epoch,
      preservingFrozen: holdingFrozen || pipHasFrozen)
    await joined.value
    guard token == generation else { return }
    setState(.paused)
  }

  private func reconnectLive(purpose: OpenPurpose = .liveReconnect) async throws {
    guard let source, source.isLive, commandIntent == .playing else {
      throw PlaybackFailure.cancelled
    }
    livePhase = .reconnecting
    let (token, joined) = beginOperation(.preparing, presentation: .preserveFrozen)
    await applyRate()
    await joined.value
    guard token == generation, commandIntent == .playing else {
      throw PlaybackFailure.cancelled
    }
    let position: CMTime
    if purpose == .dvrPlayback, let payload = source.currentDVR {
      position = payload.clock.target
    } else {
      position = await output.currentTime
    }
    let flushed = await output.beginEpoch(
      at: position.isNumeric ? position : .zero, epoch: epoch,
      preservingFrozen: holdingFrozen)
    guard token == generation, commandIntent == .playing else {
      throw PlaybackFailure.cancelled
    }
    guard flushed else {
      fail(.failed(code: -1))
      throw PlaybackFailure.failed(code: -1)
    }
    _ = try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation {
          (completion: CheckedContinuation<PlaybackCatalog, Error>) in
          preparing = completion
          launch(
            source: source, purpose: purpose, service: service,
            generation: token, seek: nil)
        }
      }, onCancel: { [weak self] in Task { await self?.cancelReconnect(token) } })
    guard token == generation, commandIntent == .playing, livePhase == .reconnecting else {
      throw PlaybackFailure.cancelled
    }
    livePhase = .connected
    setState(.playing)
    reconcileMonitor()
    _ = await pump()
    wake.signal()
  }

  /// A live reader that fell behind has lost its place in the broadcast. Crossing the hole
  /// would leave samples ahead of the clock and stop the reader again, so playback restarts
  /// at the live position with a new clock.
  private func rejoinLive(worker: PlaybackWorkerFailureState?) {
    let cached = output.recoveryCache.load()
    let matching = cached.flatMap {
      $0.epoch == epoch && $0.videoRevision == videoRevision ? $0 : nil
    }
    recoveryStates.append(
      .init(
        observedAt: DispatchTime.now().uptimeNanoseconds,
        generation: generation, epoch: epoch, videoRevision: videoRevision,
        input: source?.liveReaderState, output: matching, worker: worker,
        pendingMediaBytes: pending.bytes, retainedOutputBytes: history.bytes))
    if recoveryStates.count > 4 { recoveryStates.removeFirst() }
    #if DEBUG
      videoDiagnosticTick(at: diagnosticUptime(), force: true)
      finishVideoDiagnostics(.liveRecovery)
    #endif
    report(
      PlaybackDiagnostic(
        code: Int32(KIRINO_IO_ERROR.rawValue), recoverable: true,
        origin: .workerStep, context: .init(generation: generation, inputFailure: .readerFellBehind)
      ))
    let id = UUID()
    let task = Task<Void, Error> { [weak self] in
      guard let self else { return }
      await self.pauseLive()
      do { try await self.reconnectLive() } catch {
        if error as? PlaybackFailure != .cancelled {
          await self.failRejoin(error as? PlaybackFailure ?? .failed(code: -1))
        }
        throw error
      }
    }
    liveReconnect = (id, task)
    Task { [weak self] in
      _ = try? await task.value
      await self?.finishRejoin(id)
    }
  }
  private func failRejoin(_ failure: PlaybackFailure) {
    guard state != .failed else { return }
    fail(failure)
  }
  private func finishRejoin(_ id: UUID) {
    if liveReconnect?.id == id { liveReconnect = nil }
  }

  private func cancelReconnect(_ token: UInt64) async {
    guard token == generation else { return }
    await pause()
  }

  private func beginAudioRoute(
    _ incoming: AudioRouteSnapshot, reevaluate: Bool,
    registration: AudioSessionRegistration
  ) {
    guard state != .idle, incoming.revision > (audioRoute.snapshot?.revision ?? 0) else {
      return
    }
    let same = audioRoute.snapshot?.sameOutput(as: incoming) ?? false
    let gainsReason = incoming.reason != 0 && audioRoute.snapshot?.reason != incoming.reason
    let snapshot = same ? incoming.fillingMetadata(from: audioRoute.snapshot!) : incoming
    if same, !reevaluate, !gainsReason {
      audioRoute.snapshot = snapshot
      emitAudioSessionUpdate()
      return
    }
    let token = UUID()
    let sourceToken = sourceIncarnation
    audioRoute.snapshot = snapshot
    audioRoute.pending = token
    audioRouteGateRevision += 1
    let gateRevision = audioRouteGateRevision
    if !same || audioRoute.recovery == nil {
      audioRoute.resumePlaying =
        commandIntent == .playing && (state == .playing || state == .buffering)
      audioRoute.resumeOperation = userOperationRevision
      startAudioRouteRecovery()
    }
    refreshIntent()
    emitAudioSessionUpdate()
    Task { [self] in
      await output.setRouteBlocked(true, revision: gateRevision)
      let accepted = await registration.acceptRoute(snapshot)
      guard audioRoute.pending == token, sourceIncarnation == sourceToken,
        audioRegistration?.scope.observer == registration.scope.observer
      else { return }
      if let actual = registration.routeSnapshot(), !actual.sameOutput(as: snapshot),
        let tagged = registration.scope.event(.routeChanged(actual)),
        case .routeChanged(let current, let reevaluate) = tagged.signal
      {
        beginAudioRoute(current, reevaluate: reevaluate, registration: registration)
        return
      }
      if !accepted {
        audioRoute.pending = nil
        audioRoute.accepted = false
        outputRecovering = false
        refreshIntent()
        emitAudioSessionUpdate()
        await pausePlayback()
        if let episode = audioInterruption.episode, audioInterruption.state == .resumable {
          await finishAudioInterruption(episode.token)
        }
        return
      }
      while let recovery = audioRoute.recovery {
        let recoveryEpoch = audioRoute.recoveryEpoch
        let success = await recovery.value
        guard audioRoute.pending == token, sourceIncarnation == sourceToken,
          audioRegistration?.scope.observer == registration.scope.observer
        else { return }
        if recoveryEpoch != audioRoute.recoveryEpoch { continue }
        if !success, generation == audioRoute.recoveryGeneration {
          fail(.failed(code: -1))
          return
        }
        break
      }
      audioRoute.pending = nil
      audioRoute.accepted = true
      outputRecovering = false
      await output.setRouteBlocked(false, revision: gateRevision)
      guard sourceIncarnation == sourceToken, !audioRoute.blocksOutput else { return }
      await followRouteWithAudioOutput()
      guard sourceIncarnation == sourceToken, !audioRoute.blocksOutput else { return }
      if pipEnabled, let catalog, state == .playing || state == .buffering {
        await pipBranch.recover(
          scope: PresentationScope(
            sourceID: catalog.sourceID, generation: generation, epoch: epoch),
          captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
          videoRevision: videoRevision,
          position: await output.currentTime)
      }
      refreshIntent()
      if let episode = audioInterruption.episode, audioInterruption.state == .resumable {
        await finishAudioInterruption(episode.token)
      } else if audioRoute.resumePlaying, audioRoute.resumeOperation == userOperationRevision,
        commandIntent == .playing, state == .paused, audioInterruption.state == .inactive
      {
        try? await playPlayback()
      } else {
        _ = await pump()
      }
      emitAudioSessionUpdate()
    }
  }
  private func startAudioRouteRecovery() {
    epoch += 1
    let token = generation
    let recoveryEpoch = epoch
    let gateRevision = audioRouteGateRevision
    audioRoute.recoveryGeneration = token
    audioRoute.recoveryEpoch = recoveryEpoch
    outputRecovering = true
    refreshIntent()
    audioRoute.recovery = Task { [self] in
      guard token == generation, recoveryEpoch == epoch else { return false }
      await output.setRouteBlocked(true, revision: gateRevision)
      let observed = await output.observePresentation(output: .normal)
      guard token == generation, recoveryEpoch == epoch else { return false }
      let position = !anchored ? pending.firstPTS ?? observed.clock : observed.clock
      guard position.isNumeric else { return false }
      history.trim(at: position, protecting: observed.surfaceID)
      replay = history.samples
      return await output.beginEpoch(
        at: position, epoch: recoveryEpoch, preservingFrozen: holdingFrozen)
    }
  }
  private func monitorOutput() {
    guard outputMonitor == nil else { return }
    let output = output
    outputMonitor = Task { [weak self] in
      for await event in output.events {
        guard let self else { return }
        await self.receiveOutput(event)
      }
    }
  }
  private func receiveOutput(_ event: OutputEvent) async {
    outputEventCount += 1
    if event == .pictureInPictureVideoRequiresFlush {
      if await recoverPictureInPictureIfNeeded() { _ = await pump() }
      return
    }
    if event == .normalVideoRequiresFlush {
      guard normalActivity == .active, state != .idle, state != .failed else { return }
      let route = outputRouteRevision
      let token = generation
      let timeline = epoch
      guard await output.normalVideoRequiresFlush, normalActivity == .active,
        route == outputRouteRevision, token == generation, timeline == epoch,
        state != .idle, state != .failed
      else { return }
      let ready = await output.setNormalActivity(.init(activity: .active, routeRevision: route))
      guard ready, normalActivity == .active, route == outputRouteRevision,
        token == generation, timeline == epoch, state != .idle, state != .failed
      else { return }
      await seedInlinePresentation(route: route, generation: token)
      guard normalActivity == .active, route == outputRouteRevision,
        token == generation, timeline == epoch
      else { return }
      requestCaptions(at: await output.currentTime)
      wake.signal()
      _ = await pump()
      return
    }
    if event == .routeChanged, let registration = audioRegistration,
      let route = registration.routeSnapshot(),
      let tagged = registration.scope.event(.routeChanged(route))
    {
      if case .routeChanged(let snapshot, let reevaluate) = tagged.signal {
        beginAudioRoute(snapshot, reevaluate: reevaluate, registration: registration)
      }
      return
    }
    if audioRoute.pending != nil {
      if case .automaticFlush = event { startAudioRouteRecovery() }
      if case .failed(let code, let origin, let platform) = event {
        failOutput(code: code, origin: origin, platform: platform)
      }
      return
    }
    guard state != .idle else { return }
    if case .failed(let code, let origin, let platform) = event {
      failOutput(code: code, origin: origin, platform: platform)
      return
    }
    guard state == .playing || state == .paused || state == .buffering else { return }
    guard anchored || !pending.isEmpty else { return }
    let token = generation
    let current = await output.currentTime
    guard token == generation else { return }
    let position: CMTime
    if !anchored, let first = pending.firstPTS {
      position = first
    } else if case .automaticFlush(let time) = event, let time, time.isNumeric {
      position = time
    } else {
      position = current
    }
    guard await restartOutputEpoch(at: position, generation: token) else { return }
    _ = await pump()
    wake.signal()
  }

  private func restartOutputEpoch(at position: CMTime, generation token: UInt64) async -> Bool {
    epoch &+= 1
    let resetEpoch = epoch
    outputRecovering = true
    refreshIntent()
    publishInformationNotice()
    history.trim(at: position)
    replay = history.samples
    await applyRate()
    _ = await output.beginEpoch(at: position, epoch: resetEpoch, preservingFrozen: holdingFrozen)
    guard token == generation, resetEpoch == epoch else { return false }
    outputRecovering = false
    refreshIntent()
    return true
  }

  private var pausedSeekVideo: Bool {
    state == .paused && decodedSeekStart != nil && hasVideoOutput
      && !videoSupply.submittedEnd.isNumeric
  }
  private var canPump: Bool {
    state == .playing || state == .buffering || pausedSeekVideo
      || state == .paused && source?.isLive == false && holdingFrozen
  }
  private var shouldMonitor: Bool {
    canPump
      && (audioIntent.requested != .disabled || videoIntent.requested != .disabled)
  }

  private func stopMonitor() {
    timer?.task.cancel()
    timer = nil
  }

  private func reconcileMonitor() {
    guard shouldMonitor else {
      stopMonitor()
      return
    }
    guard timer == nil else { return }
    let id = UUID()
    let initial = monitorInterval
    let task = Task { [weak self] in
      let waiter = PlaybackMonitorWaiter()
      var interval = initial
      while !Task.isCancelled {
        do { try await waiter.wait(interval) } catch { break }
        guard !Task.isCancelled, let next = await self?.monitorStep(id: id) else { break }
        interval = next
      }
      await self?.monitorFinished(id: id)
    }
    timer = (id, task)
  }

  private var steadyPlayback: Bool {
    state == .playing && startup == .running && seeking == nil
      && !outputRecovering && !pipEnabled && pipTransition == nil && !holdingFrozen
  }
  private var monitorInterval: PlaybackMonitorInterval {
    guard steadyPlayback else { return .init(milliseconds: limits.monitorMilliseconds) }
    guard normalActivity == .active, pending.first(.video) != nil else {
      return .init(milliseconds: limits.steadyMonitorMilliseconds)
    }
    return limits.steadyMonitorInterval(
      videoLead: CMTimeSubtract(videoSupply.submittedEnd, positionClock.cmTime),
      rate: consumptionRate)
  }

  private func monitorStep(id: UUID) async -> PlaybackMonitorInterval? {
    guard timer?.id == id, shouldMonitor else { return nil }
    _ = await pump()
    return timer?.id == id && shouldMonitor ? monitorInterval : nil
  }

  private func monitorFinished(id: UUID) {
    guard timer?.id == id else { return }
    timer = nil
    reconcileMonitor()
  }

  func receive(_ event: WorkerEvent) async -> Bool {
    guard event.generation == generation else {
      if case .media(let media, _) = event { media.releaseStaging() }
      return true
    }
    switch event {
    case .seekPrepared(let start, _):
      if case .end = start, seeking != nil, decodedSeekStart == nil {
        fail(.failed(code: Int32(KIRINO_END.rawValue)))
        return false
      }
      if case .sample(let stamp) = start { decodedSeekStart = stamp }
      if seeking != nil { await finishSeekIfReady() }
    case .progress(let progress, _):
      #if DEBUG
        videoDiagnosticState.progressReceivedAt = diagnosticUptime()
      #endif
      acquisitionBytes = progress.inputBytes
      if let previous = nativeEpoch, progress.epoch < previous { return true }
      if nativeEpoch != progress.epoch {
        let position =
          progress.epochStart.valid
          ? progress.epochStart.cmTime : await output.currentTime
        _ = await adoptNativeEpoch(progress.epoch, at: position)
      }
      if let rate = progress.seekRate, rate.scope.generation == generation,
        rate.scope.nativeEpoch == nativeEpoch,
        rate.scope.observation.source == source?.sourceID,
        rate.value == nil
          || (rate.scope.track
            == (recordingSeekKind == .video
              ? videoSelectionSnapshot.appliedTrack : audioSelectionSnapshot.appliedTrack)
            && rate.scope.mediaRevision
              == (recordingSeekKind == .video ? videoRevision : audioRevision))
      {
        recordingSeekRate = rate
        publishPosition()
      }
      if progress.audioRevision == audioRevision, progress.audioDrained {
        audioSupply.phase = .drained
      }
      if progress.videoRevision == videoRevision, progress.videoDrained {
        videoSupply.phase = .drained
      }
      let overflows = progress.videoOverflows > nativeVideoOverflows
      let recoveryLimit =
        progress.metrics.videoRecoveryLimits > nativeMetrics.videoRecoveryLimits
      nativeMetrics = progress.metrics
      nativeVideoOverflows = progress.videoOverflows
      for (observed, cause) in [
        (overflows, PlaybackDiagnosticCause.videoOverflow),
        (recoveryLimit, .videoRecoveryLimit),
      ] where observed {
        report(
          PlaybackDiagnostic(
            code: Int32(KIRINO_LIMIT.rawValue), recoverable: true, cause: cause,
            origin: .workerStep, context: .init(generation: generation)))
      }
      publishAdmission()
      updateAudioSearch()
      if audioSupply.phase == .drained && !hasPendingAudio && startup == .waitingForAudio {
        startup = .waitingForMedia
      }
      if state == .playing || state == .buffering {
        _ = await pump()
      } else if state == .ready || state == .paused,
        catalog?.capabilities.finite == true, catalog?.capabilities.buffering == .active
      {
        // The worker can fill the cache while the presentation clock is stopped.
        publishPosition()
      }
    case .audioSelection(let result, _):
      guard let catalog, result.sourceID == catalog.sourceID,
        result.requestRevision == audioIntent.revision,
        audioRevision == .max || result.outputRevision >= audioRevision
      else { return true }
      let token = generation
      let preserving =
        audioRevision == result.outputRevision
        && audioSelectionSnapshot.appliedRevision == result.requestRevision
        && audioSelectionSnapshot.availability != .pending
      if !preserving {
        if audioRevision != result.outputRevision { inputEnded = false }
        audioPermit = nil
        audioRevision = result.outputRevision
        audioSupply = TrackSupply()
        clearAudio()
        await output.flushAudio(revision: result.outputRevision)
      }
      guard token == generation, result.requestRevision == audioIntent.revision,
        audioRevision == result.outputRevision
      else { return true }
      if let track = result.appliedTrack {
        if let heard = commercialTrack, heard != track { resetCommercialDetection() }
        commercialTrack = track
      }
      audioSelectionSnapshot = SelectionSnapshot(
        requested: audioIntent.requested, dualMono: audioIntent.dualMono,
        requestedRevision: audioIntent.revision, appliedRevision: result.appliedRevision,
        appliedTrack: result.appliedTrack, availability: result.availability,
        reason: result.reason)
      commercialNotificationsSuspended = false
      if let nativeEpoch {
        commercialDetector?.requireScope(
          generation: generation, nativeEpoch: nativeEpoch,
          audioRevision: result.outputRevision)
      }
      configureCommercialNotifications()
      if result.availability == .available, let track = result.appliedTrack {
        audioPermit = TrackOutputPermit(
          sourceID: track.sourceID, revision: result.outputRevision)
      } else if !preserving {
        audioPermit = nil
      }
      publishAdmission()
      if !preserving, startup != .running { resetStartup() }
      publishEvent(.audioSelection(audioSelectionSnapshot))
      refreshIntent()
      await applyRate()
      completePrepareIfReady()
      if !preserving, state == .buffering { setState(.playing) }
      reconcileMonitor()
      if hasEffectiveOutput, state == .playing || state == .buffering { _ = await pump() }
      wake.signal()
    case .videoSelection(let result, _):
      guard let catalog, result.sourceID == catalog.sourceID,
        result.requestRevision == videoIntent.revision,
        videoRevision == .max || result.outputRevision >= videoRevision
      else { return true }
      let token = generation
      let preserving =
        videoRevision == result.outputRevision
        && videoSelectionSnapshot.appliedRevision == result.requestRevision
        && videoSelectionSnapshot.availability != .pending
      if !preserving {
        if videoRevision != result.outputRevision { inputEnded = false }
        videoPermit = nil
        videoRevision = result.outputRevision
        videoSupply = TrackSupply()
        pipSubmittedEnd = .invalid
        await clearVideo()
        guard token == generation, result.requestRevision == videoIntent.revision,
          videoRevision == result.outputRevision
        else { return true }
        if pipEnabled || pipPrepared { await pipBranch.reset() }
        _ = await output.flushVideo(
          keepingClock: true, revision: result.outputRevision,
          preservingFrozen: holdingFrozen && source?.isLive == false)
      }
      guard token == generation, result.requestRevision == videoIntent.revision,
        videoRevision == result.outputRevision
      else { return true }
      videoSelectionSnapshot = SelectionSnapshot(
        requested: videoIntent.requested, dualMono: nil,
        requestedRevision: videoIntent.revision, appliedRevision: result.appliedRevision,
        appliedTrack: result.appliedTrack, availability: result.availability,
        reason: result.reason)
      if result.availability == .available, let track = result.appliedTrack {
        videoPermit = TrackOutputPermit(
          sourceID: track.sourceID, revision: result.outputRevision)
      } else if !preserving {
        videoPermit = nil
      }
      publishAdmission()
      if !preserving, startup != .running { resetStartup() }
      publishEvent(.videoSelection(videoSelectionSnapshot))
      refreshIntent()
      await applyRate()
      completePrepareIfReady()
      if !preserving, state == .buffering { setState(.playing) }
      reconcileMonitor()
      if hasEffectiveOutput, state == .playing || state == .buffering { _ = await pump() }
      wake.signal()
    case .capabilities(let capabilities, _):
      guard let catalog, catalog.sourceID == capabilities.sourceID,
        capabilities.revision > catalog.capabilities.revision
      else { return true }
      self.catalog = catalog.updating(capabilities: capabilities)
      pipBindingGate?.signal()
      publishEvent(.capabilities(capabilities))
    case .captions(let timeline, _):
      captions = timeline
      captionResults.removeAll()
      captionRevision &+= 1
      if !holdingFrozen { captionPresentation.update(captionScope) }
    case .catalog(let catalog, _):
      guard
        state == .preparing || state == .ready || state == .playing || state == .paused
          || state == .buffering
      else { return true }
      guard catalog.tracks.contains(where: { $0.kind == .audio || $0.kind == .video }) else {
        fail(.unsupported)
        return true
      }
      if let previous = self.catalog, previous.serviceID != catalog.serviceID {
        resetCommercialDetection()
        commercialNotificationsSuspended = true
        configureCommercialNotifications()
      }
      self.catalog = catalog
      if startup != .running { resetStartup() }
      if !catalog.finite { playbackRate = 1 }
      publishEvent(.catalog(catalog))
      let token = generation
      let position = await trackSelectionPosition()
      guard token == generation else { return true }
      sendAudioSelection(in: catalog, position: position)
      run?.worker.selectVideo(
        VideoSelectionCommand(videoIntent.resolve(in: catalog, position: position)))
    case .media(let media, _):
      defer { if !pending.contains(media) { media.releaseStaging() } }
      if !accepts(media) {
        return true
      }
      guard
        state == .ready || state == .playing || state == .paused || state == .buffering
          || state == .preparing && dvrPreparationPending || seeking != nil
      else { return true }
      guard media.bytes <= limits.maxMediaBytes else {
        fail(.limit)
        return true
      }
      if media.kind == .video { noteVideoDecoded(media) }
      let total = media.bytes + pending.bytes
      peakPendingBytes = max(
        peakPendingBytes, total, run?.worker.events.admission.peakBytes ?? 0)
      peakAudioStagingBytes = max(
        peakAudioStagingBytes, run?.worker.events.admission.peakAudioBytes ?? 0)
      peakVideoStagingBytes = max(
        peakVideoStagingBytes, run?.worker.events.admission.peakVideoBytes ?? 0)
      guard
        await adoptNativeEpoch(
          media.nativeEpoch, at: CMSampleBufferGetPresentationTimeStamp(media.sample)),
        event.generation == generation
      else { return true }
      publishAdmission()
      if !accepts(media) {
        return true
      }
      evidence.append(media, epoch: epoch)
      let canPresentPiP =
        catalog.map {
          OutputSamples.canPresentInPictureInPicture(
            media,
            scope: .init(sourceID: $0.sourceID, generation: generation, epoch: epoch))
        } ?? false
      var deferredPiP =
        canPresentPiP
        && (pipTransition?.enabled == true
          || pipEnabled
            && (history.hasUnadmittedPiPHandover(at: positionClock.cmTime)
              || pending.hasDeferredPiP))
      var admittedToPiP = false
      if deferredPiP, !media.sharedStaged { return false }
      if media.kind == .video, pipEnabled, !deferredPiP, let catalog {
        let offered = await pipBranch.offer(
          media,
          scope: PresentationScope(
            sourceID: catalog.sourceID, generation: generation, epoch: epoch),
          captionScope: pipCaptionScope, timeline: captions, catalog: catalog)
        guard event.generation == generation, accepts(media) else { return true }
        admittedToPiP = offered == .admitted
        if offered == .backpressure {
          guard media.sharedStaged else { return false }
          deferredPiP = true
        }
      } else if media.kind == .video, pipPrepared, !deferredPiP, let catalog {
        await pipBranch.offerSeed(
          media,
          scope: .init(
            sourceID: catalog.sourceID,
            generation: generation, epoch: epoch),
          stationary: state != .playing && state != .buffering)
        guard event.generation == generation, accepts(media) else { return true }
      } else if !deferredPiP {
        media.releasePiPStaging()
      }
      if canPresentPiP, !admittedToPiP,
        pipEnabled || pipTransition?.enabled == true
      {
        guard media.sharedStaged else { return false }
        deferredPiP = true
      }
      if !media.sharedStaged { return true }
      guard pending.canAppend(media) else {
        if startup == .waitingForAudio {
          startup = .waitingForMedia
          if seeking != nil { await finishSeekIfReady() } else { _ = await pump() }
        }
        return false
      }
      pending.append(media, deferredPiP: deferredPiP)
      if media.kind == .video {
        videoIsHLG = SDRDisplayConverter.isHLG(media.sample)
        applyCaptionHDRGain()
      }
      prefetchDisplayForm(media)
      if seeking != nil {
        await finishSeekIfReady()
      } else if media.kind == .video || !holdsAudio(at: positionClock.cmTime) {
        _ = await pump()
      }
    case .diagnostic(let diagnostic, _):
      report(diagnostic)
    case .failed(let failure, _, let diagnostic, let worker):
      if diagnostic?.refusedVideoFormat == true { observedVideoDecode = .refused }
      if seeking == nil, commandIntent == .playing, livePhase == .connected,
        source?.liveReaderFellBehind == true
      {
        rejoinLive(worker: worker)
      } else if seeking == nil, failure == .failed(code: 6), !pending.isEmpty || lastEnd.isNumeric {
        terminalFailure = failure
        terminalDiagnostic = diagnostic
        terminalWorker = worker
        inputEnded = true
        if startup == .waitingForAudio { startup = .waitingForMedia }
        if state == .buffering { setState(.playing) }
        _ = await pump()
      } else {
        fail(failure, diagnostic: diagnostic, worker: worker)
      }
    case .ended(_, let endedAudio, let endedVideo):
      guard endedAudio == nil || endedAudio == audioRevision,
        endedVideo == nil || endedVideo == videoRevision
      else { return true }
      inputEnded = true
      audioSupply.phase = .drained
      videoSupply.phase = .drained
      if startup == .waitingForAudio && !hasPendingAudio { startup = .waitingForMedia }
      if seeking != nil {
        if pending.isEmpty { fail(.failed(code: 2)) } else { await finishSeekIfReady() }
        return true
      }
      _ = await pump()
    }
    return true
  }

  private func publishAdmission() {
    run?.worker.events.admission.accept(
      generation: generation, epoch: nativeEpoch, audio: audioRevision, video: videoRevision)
  }

  private func adoptNativeEpoch(_ incoming: UInt64, at position: CMTime) async -> Bool {
    guard let previous = nativeEpoch else {
      nativeEpoch = incoming
      publishAdmission()
      return true
    }
    guard incoming >= previous else { return false }
    guard incoming != previous else { return true }
    nativeEpoch = incoming
    resetCommercialDetection()
    if audioRevision != .max {
      commercialDetector?.requireScope(
        generation: generation, nativeEpoch: incoming,
        audioRevision: audioRevision)
    }
    recordingSeekRate = nil
    publishAdmission()
    guard position.isNumeric else {
      fail(.invalidValue)
      return false
    }
    let token = generation
    epoch &+= 1
    if pipEnabled || pipPrepared { await pipBranch.reset() }
    let nextEpoch = epoch
    pending.clear()
    evidence.clear()
    history.clear()
    replay.removeAll()
    audioSupply.submittedEnd = .invalid
    videoSupply.submittedEnd = .invalid
    audioSupply = TrackSupply()
    videoSupply = TrackSupply()
    pipSubmittedEnd = .invalid
    outputRecovering = true
    anchored = false
    resetStartup()
    captionRevision &+= 1
    if !holdingFrozen { captionPresentation.update(captionScope) }
    refreshIntent()
    await applyRate()
    let flushed = await output.beginEpoch(
      at: position, epoch: nextEpoch, preservingFrozen: holdingFrozen)
    guard token == generation, nextEpoch == epoch else { return false }
    guard flushed else {
      fail(.failed(code: -1))
      return false
    }
    outputRecovering = false
    refreshIntent()
    return true
  }

  private func completePrepareIfReady() {
    guard state == .preparing, seeking == nil, !dvrPreparationPending, let catalog,
      audioSelectionSnapshot.availability != .pending
        || audioSelectionSnapshot.reason == .awaitingConfiguration && videoAccepted,
      videoSelectionSnapshot.availability != .pending
        || videoSelectionSnapshot.reason == .awaitingConfiguration && audioAccepted
    else { return }
    operationDeadline?.cancel()
    operationDeadline = nil
    setState(.ready)
    let completion = preparing
    preparing = nil
    completion?.resume(returning: catalog)
  }
  private func resetStartup() {
    startup =
      (audioAccepted
        || audioSelectionSnapshot.availability == .pending
          && audioSelectionSnapshot.reason != .awaitingConfiguration)
        && catalog?.tracks.contains(where: { $0.kind == .audio }) == true
      ? .waitingForAudio : .waitingForMedia
  }
  private var canAnchor: Bool {
    startup != .waitingForAudio || pending.first(.audio) != nil
  }
  private func finishSeekIfReady() async {
    guard canAnchor, let start = decodedSeekStart, seeking != nil else { return }
    let pts = start.pts.cmTime
    let token = generation
    let outputEpoch = epoch
    let selectionRevision = audioRevision
    let flushed = await output.beginEpoch(
      at: pts, epoch: outputEpoch, preservingFrozen: holdingFrozen)
    guard token == generation, outputEpoch == epoch, selectionRevision == audioRevision,
      canAnchor, let seek = seeking
    else { return }
    guard flushed else {
      fail(.failed(code: -1))
      return
    }
    seeking = nil
    completingSeek = seek.completion
    operationDeadline?.cancel()
    operationDeadline = nil
    anchored = true
    sourceClockAnchored = true
    positionClock = PlaybackTime(pts, epoch: epoch)
    setState(seek.resume ? .playing : .paused)
    publishPosition(informationPublication(), sampleOverride: decodedSeekStart, immediate: true)
    let result = SeekResult(requested: seek.requested, actual: positionTracker.current)
    while pumping, token == generation, completingSeek != nil {
      let stamp = pumpFinished.stamp
      await pumpFinished.wait(after: stamp)
    }
    guard token == generation, completingSeek != nil else { return }
    _ = await pump()
    guard token == generation, let completion = completingSeek else { return }
    completingSeek = nil
    completion.resume(returning: result)
    wake.signal()
  }

  func pump() async -> Bool {
    guard canPump else { return false }
    guard !pumping else {
      pumpRequested = true
      return true
    }
    pumping = true
    defer {
      pumping = false
      pumpFinished.signal()
    }
    repeat {
      pumpRequested = false
      switch await pumpStep() {
      case .stopped: return false
      case .backpressure:
        if !pumpRequested { return true }
      case .progress: break
      }
    } while (!pending.isEmpty || !replay.isEmpty) && canPump
      && !outputRecovering
    return canPump
  }

  private func pumpStep() async -> PumpStepResult {
    guard canPump, !outputRecovering else { return .stopped }
    guard hasEffectiveOutput else { return .stopped }
    let token = generation
    let outputEpoch = epoch
    if pipEnabled {
      await pipBranch.pump()
      let end = await pipBranch.submittedEnd
      guard token == generation, outputEpoch == epoch else { return .progress }
      pipSubmittedEnd = end
    }
    guard token == generation, outputEpoch == epoch else { return .progress }
    #if DEBUG
      let diagnosticOperation = beginDiagnosticOutputOperation()
    #endif
    let presentation = await output.observePresentation(
      output: .normal, reusingDisplayedFor: steadyPlayback ? limits.steadyDisplayedReuse : .zero)
    #if DEBUG
      endDiagnosticOutputOperation(diagnosticOperation)
    #endif
    guard token == generation, outputEpoch == epoch else { return .progress }
    let currentPosition = presentation.clock
    publishCommercialBreaks(at: currentPosition)
    positionClock = PlaybackTime(currentPosition, epoch: epoch)
    if anchored { captions?.advance(at: positionClock, nativeEpoch: nativeEpoch) }
    run?.worker.events.admission.updatePosition(
      anchored ? PlaybackTime(currentPosition, epoch: epoch) : .invalid)
    guard token == generation, outputEpoch == epoch else { return .progress }
    await reconcileFrozenPresentation(presentation, generation: token)
    guard token == generation else { return .stopped }
    let displayedPTS: PlaybackTime?
    if normalActivity != .active, pipActualActive {
      let pip = await pipBranch.observation()
      guard token == generation, outputEpoch == epoch else { return .progress }
      if case .available(let video) = pip {
        displayedPTS = video.identity.pts
      } else {
        displayedPTS = nil
      }
    } else {
      let displayed = presentation.surfaceID.flatMap { history.displayedVideo(on: $0) }
      displayedPTS = displayed.map { PlaybackTime($0.pts, epoch: epoch) }
      #if DEBUG
        videoDiagnosticState.displayedScope = videoDiagnosticScope
        videoDiagnosticState.displayedPTS = displayed.flatMap { diagnosticSeconds($0.pts) }
        videoDiagnosticState.displayedSerial = displayed?.sampleID?.serial
      #endif
    }
    if displayedPTS != notifiedPresentation {
      notifiedPresentation = displayedPTS
      informationPresentationRevision &+= 1
    }
    publishInformationNotice()
    history.trim(
      at: currentPosition, protecting: normalActivity == .active ? presentation.surfaceID : nil,
      retainingDisplayLag: limits.maxDisplayLag)
    evidence.trim(at: currentPosition)
    await pumpPiPHandover(at: currentPosition)
    guard token == generation, outputEpoch == epoch else { return .progress }
    if state == .paused && !pausedSeekVideo { return .backpressure }
    let audioHeld = holdsAudio(at: currentPosition)
    var backpressured = audioHeld
    var audioBackpressured = false
    let audio =
      state == .paused || audioHeld
      ? nil : replay.first { $0.kind == .audio } ?? pending.first(.audio)
    let video =
      pipTransition?.enabled == true
      ? nil
      : replay.first { $0.kind == .video } ?? pending.first(.video)
    var candidates = [audio, video].compactMap { $0 }
    // Once PCM covers the clock, a frame due now cannot wait for the rest of the audio backlog.
    if candidates.count == 2, let video, state == .playing, startup == .running,
      normalActivity == .active,
      replay.isEmpty, currentPosition.isNumeric, audioSupply.submittedEnd.isNumeric,
      CMTimeCompare(currentPosition, audioSupply.submittedEnd) < 0,
      CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(video.sample), currentPosition) <= 0
    {
      candidates.swapAt(0, 1)
    }
    supply: for media in candidates {
      switch await supplyMedia(media, generation: token, outputEpoch: outputEpoch) {
      case .progress:
        backpressured = false
        break supply
      case .backpressure:
        backpressured = true
        if media.kind == .audio { audioBackpressured = true }
        if startup == .waitingForAudio { break supply }
      case .stopped: return .stopped
      }
    }
    let position = await output.currentTime
    guard token == generation, outputEpoch == epoch, canPump || state == .paused else {
      return .stopped
    }
    publishCommercialBreaks(at: position)
    positionClock = PlaybackTime(position, epoch: epoch)
    if anchored { captions?.advance(at: positionClock, nativeEpoch: nativeEpoch) }
    publishPosition()
    if !captionRequestIsCurrent(at: position) { requestCaptions(at: position) }
    guard token == generation else { return .stopped }
    if state == .paused { return .backpressure }
    if inputEnded, pending.isEmpty, replay.isEmpty,
      !lastEnd.isNumeric || CMTimeCompare(position, lastEnd) >= 0
    {
      if let failure = terminalFailure {
        fail(failure, diagnostic: terminalDiagnostic, worker: terminalWorker)
      } else {
        setState(.ended)
        await applyRate()
      }
      return .stopped
    }
    let pipEnd = pipEnabled ? pipSubmittedEnd : CMTime.invalid
    if pipEnd.isNumeric {
      if startup == .waitingForMedia {
        startup = .running
        refreshIntent()
      }
    }
    let videoEnd =
      pipEnd.isNumeric
        && (!videoSupply.submittedEnd.isNumeric
          || CMTimeCompare(pipEnd, videoSupply.submittedEnd) > 0)
      ? pipEnd : videoSupply.submittedEnd
    let audioGates = audioAccepted && (audioSupply.gatesClock || hasPendingAudio)
    let supplied =
      audioGates
      ? audioSupply.submittedEnd
      : videoAccepted ? videoEnd : audioSupply.submittedEnd
    let exhausted =
      position.isNumeric && supplied.isNumeric && CMTimeCompare(position, supplied) >= 0
    let audioRecoveryReady =
      !audioGates || !position.isNumeric || !supplied.isNumeric
      || CMTimeCompare(
        CMTimeSubtract(supplied, position), CMTime(value: 250, timescale: 1000)) >= 0
      || audioBackpressured || inputEnded || audioSupply.phase == .drained
    if audioBackpressured, let audio, audioRefusalExpired(audio, at: position) {
      _ = await restartOutputEpoch(
        at: CMSampleBufferGetPresentationTimeStamp(audio.sample), generation: token)
      return .progress
    }
    if !audioBackpressured { lateAudioRefusedSince = nil }
    if exhausted && (!inputEnded || audioGates && hasPendingAudio) {
      if state != .buffering {
        setState(.buffering)
        await applyRate()
      }
    } else if state == .buffering && (supplied.isNumeric || audioSupply.phase == .drained)
      && audioRecoveryReady
    {
      setState(.playing)
      await applyRate()
    }
    updateAudioSearch()
    if state == .playing { await applyRate() }
    return backpressured ? .backpressure : .progress
  }

  /// When time passes without the audio renderer running, as in a suspended process, the
  /// clock can stop past audio the full renderer refuses. At rate 0 the renderer never drains.
  private func audioRefusalExpired(_ audio: OwnedMedia, at position: CMTime) -> Bool {
    guard state == .buffering, anchored, seeking == nil, position.isNumeric,
      CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(audio.sample), position) < 0
    else {
      lateAudioRefusedSince = nil
      return false
    }
    let now = ContinuousClock.now
    guard let since = lateAudioRefusedSince else {
      lateAudioRefusedSince = now
      return false
    }
    guard since.duration(to: now) >= .milliseconds(limits.maxLateAudioRefusalMilliseconds) else {
      return false
    }
    lateAudioRefusedSince = nil
    return true
  }

  /// Whether queued audio should wait because the renderer has just refused some.
  private func holdsAudio(at position: CMTime) -> Bool {
    guard let audioRefusedAt, audioRefusedAt.duration(to: .now) < limits.audioRefusalPause,
      steadyPlayback, replay.isEmpty, !inputEnded, audioSupply.phase == .submitted,
      pending.first(.audio) != nil
    else { return false }
    return limits.audioCanWait(
      lead: CMTimeSubtract(audioSupply.submittedEnd, position), rate: consumptionRate)
  }

  private var hasPendingAudio: Bool {
    pending.first(.audio) != nil || replay.contains { $0.kind == .audio }
  }

  private func updateAudioSearch() {
    guard seeking == nil, audioAccepted, audioSupply.gatesClock,
      startup == .waitingForAudio || state == .buffering
    else {
      audioSupply.search?.lastTick = nil
      return
    }
    if audioSupply.search == nil {
      audioSupply.search = AcquisitionEpisode(firstByte: acquisitionBytes)
    }
    let acquiring =
      (state == .playing || state == .buffering)
      && pending.first(.audio) == nil && !replay.contains { $0.kind == .audio }
    audioSupply.search?.update(at: .now, acquiring: acquiring)
    guard let search = audioSupply.search else { return }
    let bytes = acquisitionBytes - min(acquisitionBytes, search.firstByte)
    guard acquiring else { return }
    let cause: PlaybackDiagnosticCause
    if bytes >= limits.maxRecoveryBytes {
      cause = .audioTemporarilyMissing(.bytes, limit: limits.maxRecoveryBytes, used: bytes)
    } else if search.active >= .milliseconds(limits.maxRecoveryMilliseconds) {
      cause = .audioTemporarilyMissing(
        .milliseconds, limit: UInt64(limits.maxRecoveryMilliseconds),
        used: search.activeMilliseconds)
    } else {
      return
    }
    audioSupply.phase = .temporarilyMissing
    temporaryAudioMissingEpisodes += 1
    audioSupply.search = nil
    if startup == .waitingForAudio { startup = .waitingForMedia }
    if state == .buffering { setState(.playing) }
    let diagnostic = PlaybackDiagnostic(
      code: Int32(KIRINO_LIMIT.rawValue), recoverable: true, cause: cause,
      origin: .outputControl, context: .init(generation: generation))
    report(diagnostic)
  }

  private func videoIsLate(_ media: OwnedMedia, at position: CMTime) -> Bool {
    let end = CMTimeAdd(
      CMSampleBufferGetPresentationTimeStamp(media.sample),
      CMSampleBufferGetDuration(media.sample))
    return position.isNumeric && end.isNumeric && CMTimeCompare(end, position) <= 0
  }

  private func supplyMedia(_ media: OwnedMedia, generation token: UInt64, outputEpoch: UInt64)
    async
    -> PumpStepResult
  {
    guard token == generation, canPump else { return .stopped }
    guard outputEpoch == epoch, !outputRecovering else { return .progress }
    if media.kind == .audio, audioSupply.phase == .temporarilyMissing, anchored {
      let position = await output.currentTime
      guard token == generation, outputEpoch == epoch else { return .progress }
      if videoIsLate(media, at: position) {
        expiredAudioBuffers += 1
        _ = pending.remove(media)
        replay.removeAll { $0 === media }
        wake.signal()
        return .progress
      }
    }
    guard accepts(media) else {
      _ = pending.remove(media)
      replay.removeAll { $0 === media }
      return .progress
    }
    let waitingForCover =
      media.kind == .video && normalActivity == .active
      && holdingFrozen && !captionPresentation.isCoverReady
    if waitingForCover && state == .paused { return .backpressure }
    if media.kind == .video, anchored {
      let position = await output.currentTime
      guard token == generation, outputEpoch == epoch, acceptsVideo(media) else {
        return .progress
      }
      if videoIsLate(media, at: position) {
        #if DEBUG
          videoDiagnosticState.discardedEnd = diagnosticSeconds(
            CMTimeAdd(
              CMSampleBufferGetPresentationTimeStamp(media.sample),
              CMSampleBufferGetDuration(media.sample)))
        #endif
        droppedVideoFrames += 1
        _ = pending.remove(media)
        replay.removeAll { $0 === media }
        wake.signal()
        return .progress
      }
    }
    // Keep the next playable frame while the renderer prepares the frozen cover.
    if waitingForCover { return .backpressure }
    let replaying = replay.contains { $0 === media }
    if media.kind == .video, pipEnabled, pending.needsPiP(media), let catalog {
      let position = await output.currentTime
      guard token == generation, outputEpoch == epoch, acceptsVideo(media) else { return .progress }
      guard !history.hasUnadmittedPiPHandover(at: position),
        videoIsWithinActiveLead(
          pts: CMSampleBufferGetPresentationTimeStamp(media.sample),
          duration: CMSampleBufferGetDuration(media.sample),
          clock: anchored ? position : .invalid, frames: max(limits.maxPiPInFlight, pipLeadFrames))
      else { return .backpressure }
      let offered = await pipBranch.offer(
        media,
        scope: .init(sourceID: catalog.sourceID, generation: token, epoch: outputEpoch),
        captionScope: pipCaptionScope, timeline: captions, catalog: catalog,
        order: .ordered)
      guard token == generation, outputEpoch == epoch, acceptsVideo(media),
        pending.contains(media)
      else { return .progress }
      if offered != .admitted { return .backpressure }
      pending.didOfferPiP(media)
    }
    let normalVideo = media.kind == .video && normalActivity == .active
    if !replaying, media.kind == .audio || normalVideo {
      switch history.admission(media) {
      case .impossible(let failure):
        fail(failure)
        return .stopped
      case .full: return .backpressure
      case .available: break
      }
    }
    let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
    if !anchored {
      guard canAnchor, let first = pending.firstPTS else { return .backpressure }
      let selectionRevision = audioRevision
      let flushed = await output.beginEpoch(
        at: first, epoch: epoch, preservingFrozen: holdingFrozen)
      guard token == generation, canPump else {
        return .stopped
      }
      guard outputEpoch == epoch, selectionRevision == audioRevision, canAnchor else {
        return .progress
      }
      guard flushed else {
        fail(.failed(code: -1))
        return .stopped
      }
    }
    guard replaying ? replay.contains(where: { $0 === media }) : pending.contains(media) else {
      return .progress
    }
    if !anchored {
      anchored = true
      sourceClockAnchored = true
      refreshIntent()
    }
    let route = outputRouteRevision
    if media.kind == .video, !normalVideo, anchored {
      let clock = await output.currentTime
      guard token == generation, outputEpoch == epoch else { return .progress }
      // Hidden outputs still drain the selected stream at the common clock.
      if CMTimeCompare(pts, clock) > 0 { return .backpressure }
    }
    let result: EnqueueResult
    if media.kind == .video && !normalVideo {
      result = .accepted
    } else {
      #if DEBUG
        let diagnosticOperation = beginDiagnosticOutputOperation()
      #endif
      if media.kind != .video {
        result = await output.enqueueAudio(
          media.sample, epoch: epoch, revision: media.audioRevision,
          maxCopyBytes: media.audioCopyBytes)
      } else if mapsForDisplay(media.sample) {
        result = await enqueueMapped(media)
      } else {
        result = await output.enqueueVideo(
          media.sample, output: .normal, epoch: epoch, revision: media.videoRevision)
      }
      #if DEBUG
        endDiagnosticOutputOperation(diagnosticOperation)
      #endif
    }
    guard token == generation else { return .stopped }
    guard outputEpoch == epoch else { return .progress }
    if !accepts(media) || media.kind == .video && route != outputRouteRevision {
      return .progress
    }
    if media.kind == .audio {
      audioRefusedAt = result == .backpressure ? .now : nil
    }
    switch result {
    case .accepted:
      if replaying {
        guard let index = replay.firstIndex(where: { $0 === media }) else {
          return .progress
        }
        replay.remove(at: index)
      } else {
        guard pending.remove(media) else { return .progress }
        if media.kind == .audio {
          currentPCMLayout = OutputSamples.layout(media.sample)
        }
        if media.kind == .audio || normalVideo { history.append(media) }
      }
      if startup == .waitingForMedia || media.kind == .audio { startup = .running }
      refreshIntent()
      if media.kind == .video {
        decodedSeekStart = nil
        if normalVideo { _ = recordNormalVideoAcceptance(media) }
      } else {
        deliveredAudioSamples += CMSampleBufferGetNumSamples(media.sample)
      }
      let end = CMTimeAdd(pts, CMSampleBufferGetDuration(media.sample))
      if media.kind == .audio {
        audioSupply.submit(until: end)
      } else {
        videoSupply.submit(until: end)
      }
      await applyRate()
      await captureFirstDVRPresentation()
      wake.signal()
    case .backpressure: return .backpressure
    case .failed, .stale:
      fail(.failed(code: -1))
      return .stopped
    }
    return .progress
  }

  /// Steady pumping runs several times per display refresh, but captions follow the screen.
  private func captionRequestIsCurrent(at position: CMTime) -> Bool {
    guard steadyPlayback, let latestCaptionRequest else { return false }
    return latestCaptionRequest.covers(
      PlaybackTime(position, epoch: epoch), within: limits.steadyDisplayedReuse,
      scope: pipCaptionScope, nativeEpoch: nativeEpoch, videoRevision: videoRevision)
  }
  private func requestCaptions(at position: CMTime) {
    guard position.isNumeric, normalActivity == .active else { return }
    let request = CaptionClockRequest(
      position: PlaybackTime(position, epoch: epoch), source: catalog?.sourceID,
      scope: pipCaptionScope, nativeEpoch: nativeEpoch, videoRevision: videoRevision,
      history: evidence)
    captionClockRequest = request
    latestCaptionRequest = request
    guard captionPump == nil else { return }
    captionPump = Task { [weak self] in await self?.pumpCaptions() }
  }
  private func pumpCaptions() async {
    defer { captionPump = nil }
    while let request = captionClockRequest {
      captionClockRequest = nil
      guard normalActivity == .active,
        request.matches(
          scope: pipCaptionScope, epoch: epoch, nativeEpoch: nativeEpoch,
          videoRevision: videoRevision)
      else { continue }
      if holdingFrozen {
        let token = generation
        if let video = await output.frozenVideo,
          case .available(let frame) = video.presentation, token == generation,
          holdingFrozen,
          request.matches(
            scope: pipCaptionScope, epoch: epoch, nativeEpoch: nativeEpoch,
            videoRevision: videoRevision)
        {
          if captionResults.isEmpty {
            let time = frame.caption.position ?? frame.identity.pts
            captionResults[.caption] = frame.caption.caption.result(
              plane: .caption, identity: frame.identity, scope: captionScope,
              position: time)
            captionResults[.superimpose] = frame.caption.superimpose.result(
              plane: .superimpose, identity: frame.identity, scope: captionScope,
              position: time)
          }
          await resolveCaptionGeometry(
            video: CaptionVideoGeometry.read(frame.sample),
            at: frame.caption.position ?? frame.identity.pts, identity: frame.identity)
          guard token == generation, holdingFrozen,
            request.matches(
              scope: pipCaptionScope, epoch: epoch, nativeEpoch: nativeEpoch,
              videoRevision: videoRevision)
          else { continue }
          await captionCoordinator.requestFrozen(
            frame.caption, identity: frame.identity, scope: captionScope)
        }
        continue
      }
      guard let catalog else { continue }
      await resolveCaptionGeometry(video: request.video, at: request.position)
      guard normalActivity == .active, !holdingFrozen,
        request.matches(
          scope: pipCaptionScope, epoch: epoch, nativeEpoch: nativeEpoch,
          videoRevision: videoRevision)
      else { continue }
      await captionCoordinator.request(
        timeline: captions, catalog: catalog,
        at: request.position, scope: captionScope)
    }
  }
  func renderCaptionImage(
    _ plane: AppliedCaptionPlane, target: CaptionTarget, fonts: CaptionFontSettings
  ) async throws -> CaptionImage? {
    guard plane.state == .available, plane.visible, let document = plane.document else {
      return nil
    }
    return try await captionCoordinator.renderImage(
      document: document, target: target, fonts: fonts)
  }
  public func captionResourceUsage() async -> CaptionResourceUsage {
    let jobs = await captionCoordinator.jobUsage
    return CaptionResourceUsage(
      native: captionBudget?.usage ?? KirinoCaptionUsage(), running: jobs.running,
      pending: jobs.pending)
  }
  private func captionContentCapacityChanged() {
    if captionContentProjector.retryIfCapacityImproved() { informationChanged(force: true) }
  }
  public func captionContent() async -> CaptionContentSnapshot {
    if livePhase == .suspended, let frozen = pausedCaptionContent {
      let planes = frozen.planes(
        projector: captionContentProjector,
        settings: captionSettings, revisions: captionSelectionRevisions)
      return captionContentSession.snapshot(
        provenance: frozen.provenance, clock: .paused,
        position: frozen.position, caption: planes.caption, superimpose: planes.superimpose,
        frozen: true)
    }
    let token = generation
    let timelineEpoch = epoch
    let native = nativeEpoch
    let selection = captionSelectionRevisions
    let position = await output.currentTime
    // A source/seek/selection may change while sampling the shared output clock.
    guard token == generation, timelineEpoch == epoch, native == nativeEpoch,
      selection == captionSelectionRevisions
    else {
      return currentCaptionContent(at: .invalid)
    }
    return currentCaptionContent(at: PlaybackTime(position, epoch: epoch))
  }
  private func currentCaptionContent(at position: PlaybackTime) -> CaptionContentSnapshot {
    let provenance = (source?.sourceID ?? catalog?.sourceID).map {
      CaptionContentProvenance(
        sourceID: $0,
        observation: catalog?.sourceID == $0
          ? catalog!.observation : AcquisitionIdentity(source: $0, acquisitionEpoch: 0),
        generation: generation, epoch: epoch, nativeEpoch: nativeEpoch)
    }
    let clock = CaptionContentSession.clock(state, anchored: sourceClockAnchored)
    let planes: CaptionContentProjector.Planes
    if state == .idle {
      let plane = CaptionContentPlane(state: .unobserved)
      planes = .init(caption: plane, superimpose: plane)
    } else if let catalog, sourceClockAnchored, position.valid,
      provenance?.sourceID == catalog.sourceID
    {
      planes = captionContentProjector.select(
        timeline: captions, catalog: catalog, at: position,
        settings: captionSettings, revisions: captionSelectionRevisions,
        expectedNativeEpoch: nativeEpoch)
    } else {
      planes = .init(caption: .init(state: .pending), superimpose: .init(state: .pending))
    }
    return captionContentSession.snapshot(
      provenance: provenance, clock: clock, position: position,
      caption: planes.caption, superimpose: planes.superimpose)
  }
  public func captionInformation(output: CaptionOutputID = .normal) async
    -> AppliedCaptionSnapshot
  {
    await appliedCaptionInformation(output: output).activity(outputActivity(output: output))
  }
  private func appliedCaptionInformation(output: CaptionOutputID) async -> AppliedCaptionSnapshot {
    if output == .pictureInPicture {
      if let frozen = await pipBranch.captionReceipt(scope: pipCaptionScope).caption {
        return frozen
      }
      return await captionCoordinator.information(output: output, scope: pipCaptionScope)
    }
    if holdingFrozen, let receipt = await presentedReceipt().0.caption { return receipt }
    return captionPresentation.appliedCaption
      ?? AppliedCaptionSnapshot(scope: captionScope, sequence: 0, image: nil, position: nil)
  }
  private func applyCaption(_ result: CaptionRenderResult) async {
    let identity = await presentedReceipt().0.identity
    guard normalActivity == .active, result.key.output == .normal, result.key.scope == captionScope
    else { return }
    if holdingFrozen {
      guard let identity, identity.scope.sourceID == result.key.source,
        identity.scope.epoch == result.key.epoch
      else { return }
    } else {
      guard result.key.epoch == epoch, result.key.source == catalog?.sourceID,
        result.key.observation == catalog?.observation
      else { return }
    }
    captionRenderCount += 1
    captionResults[result.key.plane] = result
    captionPresentation.presentPlanes(
      Array(captionResults.values), at: result.position, scope: captionScope,
      identity: identity, frozen: holdingFrozen, geometry: readyCaptionGeometry)
    if let failure = result.failure {
      publishEvent(
        .diagnostic(
          (failure == .limit ? PlaybackFailure.limit : .failed(code: -1)).diagnostic))
    }
  }

  /// Sends a diagnostic that playback continues after.
  private func report(_ diagnostic: PlaybackDiagnostic) {
    record(diagnostic)
    publishEvent(.diagnostic(diagnostic))
  }
  private func record(_ diagnostic: PlaybackDiagnostic) {
    diagnosticCount += 1
    if diagnostic.reachedLimit { limitCount += 1 }
    recentDiagnostics.record(
      diagnostic, at: DispatchTime.now().uptimeNanoseconds,
      position: positionClock.valid ? positionClock : nil)
  }
  private func failOutput(
    code: Int, origin: PlaybackDiagnosticOrigin, platform: PlaybackPlatformError?
  ) {
    fail(
      .failed(code: Int32(clamping: code)),
      diagnostic: PlaybackDiagnostic(
        code: Int32(clamping: code), recoverable: false, origin: origin,
        context: .init(generation: generation, platformError: platform)))
  }
  private func failureBudgets(worker: PlaybackWorkerFailureState?) -> [PlaybackBudgetUsage] {
    var budgets: [PlaybackBudgetUsage] = []
    let admission = run?.worker.events.admission
    for kind in [PlaybackTrack.Kind.audio, .video] {
      if let staged = admission?.usage(kind) {
        let peak =
          kind == .audio
          ? max(peakAudioStagingBytes, admission?.peakAudioBytes ?? 0)
          : max(peakVideoStagingBytes, admission?.peakVideoBytes ?? 0)
        budgets.append(
          .init(
            .stagedBytes(kind), used: staged.bytes,
            limit: limits.pendingBytesPerKind, peak: peak))
        budgets.append(
          .init(.stagedCount(kind), used: staged.count, limit: limits.pendingCount(kind)))
      }
      let retained = history.usage(kind)
      budgets.append(
        .init(.retainedBytes(kind), used: retained.bytes, limit: limits.maxRetainedOutputBytes))
      budgets.append(
        .init(.retainedFrames(kind), used: retained.frames, limit: limits.maxRetainedOutputFrames))
      if let worker {
        let packets = kind == .audio ? worker.audioPackets : worker.videoPackets
        budgets.append(
          .init(
            .packetBytes(kind), used: packets.bytes,
            limit: kind == .audio ? limits.maxAudioPacketBytes : limits.maxVideoPacketBytes,
            peak: packets.peakBytes))
        budgets.append(
          .init(
            .packetCount(kind), used: packets.count, limit: limits.maxPacketCount,
            peak: packets.peakCount))
      }
    }
    if let videoImageBudget {
      let usage = videoImageBudget.usage
      budgets.append(
        .init(
          .sharedVideoBytes,
          used: usage.image_bytes + usage.workspace_bytes + usage.cache_bytes,
          limit: videoImageBudget.policy.max_bytes, peak: usage.peak_bytes))
      budgets.append(
        .init(.sharedVideoImages, used: usage.images, limit: videoImageBudget.policy.max_images))
    }
    if let search = audioSupply.search {
      budgets.append(
        .init(
          .audioSearchBytes, used: acquisitionBytes - min(acquisitionBytes, search.firstByte),
          limit: limits.maxRecoveryBytes))
      budgets.append(
        .init(
          .audioSearchMilliseconds, used: search.activeMilliseconds,
          limit: UInt64(limits.maxRecoveryMilliseconds)))
    }
    return budgets
  }
  private func fail(
    _ failure: PlaybackFailure, diagnostic: PlaybackDiagnostic? = nil,
    worker: PlaybackWorkerFailureState? = nil
  ) {
    let budgets = failureBudgets(worker: worker)
    #if DEBUG
      finishVideoDiagnostics(.failed)
    #endif
    if source?.isLive == false, holdingFrozen {
      holdingFrozen = false
      captionPresentation.update(captionScope)
      let token = generation
      Task { [weak self] in await self?.releaseFailedRecordingPresentation(generation: token) }
    }
    if source?.isLive == true { livePhase = .failed }
    let diagnostic =
      diagnostic
      ?? PlaybackDiagnostic(
        code: failure.diagnostic.code, recoverable: false,
        cause: failure.diagnostic.cause, origin: .outputControl,
        context: .init(generation: generation))
    record(diagnostic)
    cancelCommercialSkip()
    operationDeadline?.cancel()
    operationDeadline = nil
    run?.worker.cancel()
    wake.signal()
    let report = PlaybackFailureReport(
      failure: failure, diagnostic: diagnostic, budgets: budgets, recent: recentDiagnostics.ordered,
      worker: worker, recoveries: recoveryStates)
    failureReport = report
    setState(.failed)
    publishEvent(.failure(report))
    let output = output
    let intent = intent
    Task { @OutputActor in output.setRate(intent.rate, at: .invalid) }
    preparing?.resume(throwing: failure)
    preparing = nil
    seeking?.completion?.resume(throwing: failure)
    seeking = nil
    completingSeek?.resume(throwing: failure)
    completingSeek = nil
    pumpFinished.signal()
  }
  private func releaseFailedRecordingPresentation(generation token: UInt64) async {
    guard token == generation, state == .failed else { return }
    await output.releaseFrozen()
  }

  private func applyRate() async {
    let videoWasAccepted =
      normalVideoReceipt.map {
        $0.generation == generation && $0.epoch == epoch
          && $0.videoRevision == videoRevision && $0.route == outputRouteRevision
      } ?? false
    let waitingForVideo =
      videoAccepted && normalActivity == .active
      && holdingFrozen && (!captionPresentation.isCoverReady || !videoWasAccepted)
      && !pipActualActive
    let rate = waitingForVideo ? 0 : intent.rate
    let output = output
    await OutputActor.run { output.setRate(rate, at: .invalid) }
  }
  private func applyVolume() async {
    let intent = intent
    let output = output
    await OutputActor.run {
      let volume = intent.volume
      output.setVolume(volume.value, muted: volume.muted)
    }
  }
  private func refreshIntent() {
    if state != .playing && state != .buffering { audioSupply.search?.lastTick = nil }
    intent.update(
      rate: state == .playing && anchored && startup == .running && !outputRecovering
        && !audioInterruption.blocksOutput && !audioRoute.blocksOutput
        && hasEffectiveOutput
        ? consumptionRate : 0
    )
  }
  private func setState(_ value: PlaybackState) {
    #if DEBUG
      let diagnosticStateChanged = state != value
    #endif
    publishInformationNotice()
    state = value
    if value != .failed { failureReport = nil }
    if value == .ended, source?.isLive == false, source?.isDVR == false {
      mmtApplication?.endPresentation()
    } else if value == .ended || value == .failed {
      retireMMTApplication()
    }
    if value == .ended {
      pipBindingGate?.invalidate(.ended)
    } else if value == .idle || value == .failed {
      pipBindingGate?.invalidate(.invalidated)
    } else {
      pipBindingGate?.signal()
    }
    if value == .preparing || value == .idle || value == .failed { positionClock = .invalid }
    publishPosition()
    run?.worker.events.admission.setRefilling(value == .buffering)
    refreshIntent()
    reconcileMonitor()
    #if DEBUG
      reconcileVideoDiagnostics()
      if diagnosticStateChanged, value == .paused || value == .buffering || value == .playing {
        let now =
          videoDiagnosticState.manual
          ? videoDiagnosticState.sampledAt ?? diagnosticUptime() : diagnosticUptime()
        videoDiagnosticTick(at: now, force: true)
      }
    #endif
    publishEvent(.state(value))
  }
}
