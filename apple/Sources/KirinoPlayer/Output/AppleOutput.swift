// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

@OutputActor final class AppleOutput: OutputClock {
  nonisolated let recoveryCache = RecoveryOutputCache()
  private var recoveryPublished:
    (at: UInt64, outcome: EnqueueResult, epoch: UInt64, revision: UInt64)?

  private func publishRecovery(
    _ outcome: EnqueueResult, sample: CMSampleBuffer,
    epoch: UInt64, revision: UInt64, force: Bool = false
  ) {
    guard epoch == requestedEpoch, revision == videoSelectionRevision else { return }
    let now = DispatchTime.now().uptimeNanoseconds
    let previous = recoveryPublished
    guard
      force || previous?.outcome != outcome || previous?.epoch != epoch
        || previous?.revision != revision
        || now - (previous?.at ?? 0) >= 100_000_000
    else { return }
    let renderer: PlaybackVideoOutputState.Renderer
    let errorCode: Int?
    switch backend.normalVideoState {
    case .available:
      renderer = .available
      errorCode = nil
    case .requiresFlush:
      renderer = .requiresFlush
      errorCode = nil
    case .failed(let code, _):
      renderer = .failed
      errorCode = code
    }
    let enqueue: PlaybackVideoOutputState.Enqueue
    switch outcome {
    case .accepted: enqueue = .accepted
    case .backpressure: enqueue = .backpressure
    case .stale: enqueue = .stale
    case .failed: enqueue = .failed
    }
    func seconds(_ time: CMTime) -> Double? {
      guard time.isNumeric else { return nil }
      let value = CMTimeGetSeconds(time)
      return value.isFinite ? value : nil
    }
    let supply = normalSupply.flatMap { $0.epoch == epoch && $0.revision == revision ? $0 : nil }
    recoveryCache.publish(
      .init(
        observedAt: now, epoch: epoch, videoRevision: revision,
        ready: backend.normalVideoReady, renderer: renderer, errorCode: errorCode,
        enqueue: enqueue, clockSeconds: seconds(backend.currentTime),
        samplePTS: seconds(CMSampleBufferGetPresentationTimeStamp(sample)),
        lastAcceptedEnd: supply.flatMap { seconds($0.end) }, flushing: physicalFlush != nil))
    recoveryPublished = (now, outcome, epoch, revision)
  }

  #if DEBUG
    nonisolated let diagnosticMailbox = DiagnosticMailbox<OutputDiagnosticSnapshot?>(nil)
    private var diagnosticPublishedAt: UInt64 = 0
    private var diagnosticEnqueue: (epoch: UInt64, revision: UInt64, outcome: String, at: UInt64)?
    private func publishDiagnostic(
      force: Bool = false, outcome: EnqueueResult? = nil,
      attemptedEpoch: UInt64? = nil, attemptedRevision: UInt64? = nil
    ) {
      let now = diagnosticUptime()
      if let outcome, attemptedEpoch == requestedEpoch, attemptedRevision == videoSelectionRevision
      {
        let name: String
        switch outcome {
        case .accepted: name = "accepted"
        case .backpressure: name = "backpressure"
        case .stale: name = "stale"
        case .failed: name = "failed"
        }
        diagnosticEnqueue = (requestedEpoch, videoSelectionRevision, name, now)
      }
      guard force || now - diagnosticPublishedAt >= 1_000_000_000 else { return }
      var value = backend.diagnosticSnapshot()
      value.epoch = requestedEpoch
      value.videoRevision = videoSelectionRevision
      value.flushing = physicalFlush != nil
      if let latest = diagnosticEnqueue, latest.epoch == requestedEpoch,
        latest.revision == videoSelectionRevision
      {
        value.enqueueOutcome = latest.outcome
        value.enqueueObservedAt = latest.at
      }
      diagnosticMailbox.publish(value)
      diagnosticPublishedAt = now
    }
  #endif
  let backend: any OutputBackend
  let events: AsyncStream<OutputEvent>
  private let continuation: AsyncStream<OutputEvent>.Continuation
  private(set) var audioEpoch: UInt64 = 0
  private(set) var videoEpoch: UInt64 = 0
  private var blocked = false
  private var routeBlocked = false
  private var managedAudioRoutes = false
  func setManagedAudioRoutes(_ value: Bool) { managedAudioRoutes = value }
  private var routeGateRevision: UInt64 = 0
  func setRouteBlocked(_ value: Bool, revision: UInt64) {
    guard revision >= routeGateRevision else { return }
    routeGateRevision = revision
    routeBlocked = value
    if value { backend.setRate(0, at: .invalid) }
  }
  func setAudioSpatializationPolicy(_ policy: AudioSpatializationPolicy) {
    backend.setAudioSpatializationPolicy(policy)
  }
  private var failed = false
  private(set) var gain: Float = 1
  private(set) var nonfiniteAudioSamples: UInt64 = 0
  private var revision: UInt64 = 0
  private var requestedEpoch: UInt64 = 0
  private var audioSelectionRevision: UInt64 = 0
  private var videoSelectionRevision: UInt64 = 0
  private var videoBlocked = false
  private struct NormalVideoSupply {
    let epoch, revision: UInt64
    let end: CMTime
    var recoveryAt: CMTime? = nil
  }
  private var normalSupply: NormalVideoSupply?
  private static let normalStarvationLimit = CMTime(value: 1, timescale: 2)
  private var pipBlocked = false
  private var pipFlushSerial: UInt64 = 0
  private var pipFrozen = false
  func markPictureInPictureFrozen(_ value: Bool) { pipFrozen = value }
  private var videoFlushSerial: UInt64 = 0
  private var physicalFlush: (id: UUID, task: Task<Bool, Never>)?
  private var frozen: FrozenVideo?
  private var sdrDisplay: SDRDisplayConverter?
  /// Called when mapping for an SDR screen fails; the output then shows video unmapped.
  private var onSDRDisplayFailure: (@OutputActor (SDRDisplayMappingUnavailable) -> Void)?
  func setSDRDisplayFailureHandler(
    _ handler: @escaping @OutputActor (SDRDisplayMappingUnavailable) -> Void
  ) {
    onSDRDisplayFailure = handler
  }
  var currentTime: CMTime { backend.currentTime }
  func observePresentation(
    output: CaptionOutputID, reusingDisplayedFor limit: Duration = .zero
  ) -> OutputPresentation {
    let value = backend.observePresentation(output: output, reusingDisplayedFor: limit)
    #if DEBUG
      if output == .normal { publishDiagnostic() }
    #endif
    return value
  }

  func freezeDisplayed(
    scope: PresentationScope, candidates: [OwnedMedia],
    captions: CaptionPresentationMailbox, captionScope: CaptionScope, maxBytes: Int
  ) async -> FrozenPresentationResult {
    revision &+= 1
    let request = revision
    blocked = true
    backend.setRate(0, at: .invalid)
    backend.flushAudio()
    if let previous = physicalFlush { _ = await previous.task.value }
    guard request == revision else { return .unavailable(.rendererFailed) }
    let observed = backend.observePresentation(output: .normal)
    guard observed.videoWasDisplayed, let surface = observed.surfaceID else {
      return .unavailable(.noDisplayedVideo)
    }
    guard
      let media = OutputHistory.uniqueVideo(in: candidates, on: surface),
      media.workerGeneration == scope.generation
    else { return .unavailable(.unknownSurface) }
    var copy: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_copy_video_sample(media.sample, nil, max(0, maxBytes), &copy, &bytes)
    guard status == KIRINO_OK, let copy = copy?.takeRetainedValue() else {
      return .unavailable(status == KIRINO_LIMIT ? .limit : .unsupportedPixelFormat)
    }
    captions.seal(scope: captionScope)
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch, sampleID: media.sampleID,
      trackID: media.trackID,
      pts: PlaybackTime(
        CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    let video = FrozenVideo(
      sample: copy, bytes: bytes, identity: identity, captions: captions,
      captionScope: captionScope, proof: media.clockProof)
    let shown = await displayForm(DisplaySample(sample: video.sample))
    guard request == revision else { return .unavailable(.rendererFailed) }
    let task = Task { @OutputActor [backend] in
      switch await backend.replaceDisplayed(with: shown.sample) {
      case .displayed: return true
      case .retained(let surfaceID): return surfaceID == surface
      case .failed: return false
      }
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let replaced = await task.value
    guard replaced, request == revision else { return .unavailable(.rendererFailed) }
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    frozen = video
    return video.presentation
  }

  func frozenPresentation() -> FrozenPresentationResult {
    frozen?.presentation ?? .unavailable(.noDisplayedVideo)
  }

  func releaseFrozen() { frozen = nil }
  var frozenVideo: FrozenVideo? { frozen }

  init(backend: any OutputBackend) {
    self.backend = backend
    let stream = AsyncStream.makeStream(
      of: OutputEvent.self, bufferingPolicy: .bufferingNewest(32))
    events = stream.stream
    continuation = stream.continuation
    backend.onEvent = { [weak self] event in self?.receive(event) }
  }
  deinit { continuation.finish() }

  func setRate(_ rate: Double, at time: CMTime) {
    precondition(rate.isFinite && rate >= 0 && rate <= 2)
    guard !failed, rate == 0 || !blocked && !routeBlocked else { return }
    backend.setRate(rate, at: time)
  }
  @discardableResult func flush(at time: CMTime, epoch: UInt64) async -> Bool {
    await beginEpoch(at: time, epoch: epoch, preservingFrozen: false)
  }
  func beginEpoch(at time: CMTime, epoch: UInt64, preservingFrozen: Bool) async -> Bool {
    guard epoch >= requestedEpoch else { return false }
    requestedEpoch = epoch
    precondition(time.isNumeric)
    revision &+= 1
    let request = revision
    let videoSerial = videoFlushSerial
    let pipSerial = pipFlushSerial
    let attachment = pipRendererID
    blocked = true
    normalSupply = nil
    backend.setRate(0, at: .invalid)
    if let previous = physicalFlush { _ = await previous.task.value }
    guard request == revision else { return false }
    let preserve = preservingFrozen && (frozen != nil || pipFrozen)
    let task = Task { @OutputActor [backend, tracePiPHandover] in
      if tracePiPHandover {
        print(
          "[Kirino Output Epoch] t=\(Date().timeIntervalSince1970) event=flushBegin revision=\(request) epoch=\(epoch) target=\(CMTimeGetSeconds(time)) clock=\(CMTimeGetSeconds(backend.currentTime)) preservingImage=\(preserve)"
        )
      }
      let success = await backend.flush(at: time, preservingDisplayedImage: preserve)
      if tracePiPHandover {
        print(
          "[Kirino Output Epoch] t=\(Date().timeIntervalSince1970) event=flushEnd revision=\(request) epoch=\(epoch) success=\(success) clock=\(CMTimeGetSeconds(backend.currentTime))"
        )
      }
      return success
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let success = await task.value
    guard request == revision else { return false }
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    guard success else {
      failed = true
      continuation.yield(.failed(code: -1))
      return false
    }
    audioEpoch = epoch
    videoEpoch = epoch
    if !preservingFrozen {
      frozen = nil
      pipFrozen = false
    }
    failed = false
    blocked = false
    if videoSerial == videoFlushSerial { videoBlocked = false }
    normalActivityReady =
      normalActivity.activity == .active && backend.normalVideoState == .available
    if pipSerial == pipFlushSerial, attachment == pipRendererID, pipAttachment == nil {
      pipBlocked = backend.pictureInPictureVideoState == .requiresFlush
    }
    return true
  }
  private var normalActivity = OutputActivitySnapshot(activity: .active, routeRevision: 0)
  private var normalActivityReady = true
  private var normalActivitySerial: UInt64 = 0
  private let tracePiPHandover = ProcessInfo.processInfo.environment["KIRINO_PIP_TRACE"] == "1"
  var normalVideoRequiresFlush: Bool { backend.normalVideoState == .requiresFlush }
  func setNormalActivity(_ activity: OutputActivitySnapshot) async -> Bool {
    guard activity.routeRevision >= normalActivity.routeRevision else { return false }
    let previous = normalActivity.activity
    normalActivity = activity
    normalSupply = nil
    normalActivityReady = false
    normalActivitySerial &+= 1
    let serial = normalActivitySerial
    let request = revision
    let earlier = physicalFlush?.task
    let leaving = previous == .active && activity.activity != .active
    if tracePiPHandover, leaving {
      print(
        "[Kirino Normal Handover] t=\(Date().timeIntervalSince1970) event=leaveRequested route=\(activity.routeRevision) next=\(activity.activity)"
      )
    }
    if leaving { frozen = nil }
    let task = Task { @OutputActor [weak self, backend] in
      if let earlier { _ = await earlier.value }
      guard let self, self.normalActivity == activity, self.revision == request else {
        return false
      }
      if leaving, backend.normalVideoState != .requiresFlush {
        // Only inline video is flushed; audio and the shared timebase keep running.
        if self.tracePiPHandover {
          print(
            "[Kirino Normal Handover] t=\(Date().timeIntervalSince1970) event=flushBegin route=\(activity.routeRevision)"
          )
        }
        let result = await backend.flushVideo(output: .normal, preservingDisplayedImage: false)
        if self.tracePiPHandover {
          print(
            "[Kirino Normal Handover] t=\(Date().timeIntervalSince1970) event=flushEnd route=\(activity.routeRevision) success=\(result)"
          )
        }
        return result
      }
      guard activity.activity == .active else { return true }
      if backend.normalVideoState == .requiresFlush {
        guard await backend.flushVideo(output: .normal, preservingDisplayedImage: false) else {
          return false
        }
      }
      return backend.normalVideoState == .available
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let success = await task.value
    guard normalActivity == activity, normalActivitySerial == serial, revision == request else {
      return false
    }
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    normalActivityReady =
      success && activity.activity == .active && backend.normalVideoState == .available
    if !success {
      if case .failed(let code, let platform) = backend.normalVideoState {
        receive(.failed(code: code, origin: .outputVideo, platformError: platform))
      } else {
        receive(.failed(code: -1, origin: .outputVideo))
      }
    }
    return success
  }
  /// `displayed` is `sample` in the form the normal display shows; captures keep `sample`.
  func restoreInlineFrozen(
    sample: CMSampleBuffer, displayed: CMSampleBuffer, bytes: Int,
    identity: PresentationIdentity, captions: CaptionPresentationMailbox,
    captionScope: CaptionScope, proof: NativeClockProof?
  ) -> Bool {
    guard !failed, !blocked, normalActivity.activity == .active, normalActivityReady,
      !videoBlocked
    else { return false }
    if let attachments = CMSampleBufferGetSampleAttachmentsArray(displayed, createIfNecessary: true)
      as? [NSMutableDictionary]
    {
      attachments.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
    }
    guard backend.enqueueVideo(displayed, output: .normal) == .accepted else { return false }
    frozen = FrozenVideo(
      sample: sample, bytes: bytes, identity: identity,
      captions: captions, captionScope: captionScope, proof: proof)
    return true
  }
  /// Maps for the normal display when needed. Rejection and backpressure are decided
  /// before mapping, so a refused sample costs no GPU work.
  func enqueueNormalVideo(_ sample: CMSampleBuffer, epoch: UInt64, revision: UInt64)
    async -> EnqueueResult
  {
    guard sdrDisplay != nil, SDRDisplayConverter.isHLG(sample),
      normalVideoRefusal(epoch: epoch, revision: revision) == nil
    else { return enqueueVideo(sample, output: .normal, epoch: epoch, revision: revision) }
    guard backend.normalVideoReady else {
      let result: EnqueueResult
      switch backend.normalVideoState {
      case .available: result = .backpressure
      case .requiresFlush:
        receive(.normalVideoRequiresFlush)
        result = .backpressure
      case .failed: result = .failed
      }
      noteNormalVideo(result, sample, epoch: epoch, revision: revision)
      publishRecovery(result, sample: sample, epoch: epoch, revision: revision)
      #if DEBUG
        publishDiagnostic(
          force: result == .failed, outcome: result,
          attemptedEpoch: epoch, attemptedRevision: revision)
      #endif
      return result
    }
    switch await mappedForDisplay(sample) {
    case .mapped(let mapped):
      return enqueueVideo(mapped, output: .normal, epoch: epoch, revision: revision)
    case .busy: return .backpressure
    case .unmapped:
      return enqueueVideo(sample, output: .normal, epoch: epoch, revision: revision)
    }
  }
  private enum DisplayForm {
    case mapped(CMSampleBuffer)
    case busy, unmapped
  }
  private func mappedForDisplay(_ sample: CMSampleBuffer) async -> DisplayForm {
    guard let converter = sdrDisplay, SDRDisplayConverter.isHLG(sample) else { return .unmapped }
    do { return .mapped(try await converter.convert(DisplaySample(sample: sample)).sample) } catch {
      switch error as? SDRDisplayConverter.Failure {
      case .busy: return .busy
      case .unavailable(let reason)?:
        if sdrDisplay === converter {
          sdrDisplay = nil
          onSDRDisplayFailure?(reason)
        }
        return .unmapped
      case nil: return .unmapped
      }
    }
  }
  /// `sample` as the normal display shows it now; the original when it is busy or unmapped.
  func displayForm(_ value: DisplaySample) async -> DisplaySample {
    if case .mapped(let mapped) = await mappedForDisplay(value.sample) {
      return DisplaySample(sample: mapped)
    }
    return value
  }
  /// Changes how HLG reaches the normal display. Queued video is flushed with the
  /// displayed image kept, and a frozen frame is shown again in the new form; the caller
  /// enqueues later video again.
  func setSDRDisplay(_ converter: SDRDisplayConverter?) async -> Bool {
    sdrDisplay = converter
    if let previous = physicalFlush { _ = await previous.task.value }
    guard sdrDisplay === converter else { return false }
    let held = frozen
    let task = Task { @OutputActor [weak self, backend] () -> Bool in
      guard let self else { return false }
      guard let held else {
        return await backend.flushVideo(output: .normal, preservingDisplayedImage: true)
      }
      let shown = await self.displayForm(DisplaySample(sample: held.sample))
      if case .displayed = await backend.replaceDisplayed(with: shown.sample) { return true }
      return false
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    let success = await task.value
    if physicalFlush?.id == flushID { physicalFlush = nil }
    return success
  }
  private func normalVideoRefusal(epoch: UInt64, revision: UInt64) -> EnqueueResult? {
    if failed { return .failed }
    if normalActivity.activity != .active || !normalActivityReady || blocked || routeBlocked {
      return .backpressure
    }
    if epoch != videoEpoch || revision != videoSelectionRevision { return .stale }
    if videoBlocked { return .backpressure }
    return nil
  }
  func enqueueVideo(
    _ sample: CMSampleBuffer, output: CaptionOutputID, epoch: UInt64, revision: UInt64 = 0
  )
    -> EnqueueResult
  {
    var diagnosticOutcome = EnqueueResult.failed
    defer {
      if output == .normal {
        publishRecovery(diagnosticOutcome, sample: sample, epoch: epoch, revision: revision)
        #if DEBUG
          publishDiagnostic(
            force: diagnosticOutcome == .failed, outcome: diagnosticOutcome,
            attemptedEpoch: epoch, attemptedRevision: revision)
        #endif
      }
    }
    guard !failed else { return .failed }
    guard output != .normal || normalActivity.activity == .active else {
      diagnosticOutcome = .backpressure
      return .backpressure
    }
    guard output != .normal || normalActivityReady else {
      diagnosticOutcome = .backpressure
      return .backpressure
    }
    guard !blocked, !routeBlocked else {
      diagnosticOutcome = .backpressure
      return .backpressure
    }
    guard epoch == videoEpoch, revision == videoSelectionRevision else {
      diagnosticOutcome = .stale
      return .stale
    }
    guard !videoBlocked else {
      diagnosticOutcome = .backpressure
      return .backpressure
    }
    if output == .pictureInPicture {
      guard pipAttachment == nil else { return .backpressure }
      switch backend.pictureInPictureVideoState {
      case .requiresFlush:
        receive(.pictureInPictureVideoRequiresFlush)
        return .backpressure
      case .failed: return .failed
      case .available, nil: break
      }
      guard !pipBlocked else { return .backpressure }
    }
    let result = backend.enqueueVideo(sample, output: output)
    diagnosticOutcome = result
    if output == .normal { noteNormalVideo(result, sample, epoch: epoch, revision: revision) }
    return result
  }
  private func noteNormalVideo(
    _ result: EnqueueResult, _ sample: CMSampleBuffer, epoch: UInt64, revision: UInt64
  ) {
    let supply = normalSupply.flatMap { $0.epoch == epoch && $0.revision == revision ? $0 : nil }
    switch result {
    case .accepted:
      let pts = CMSampleBufferGetPresentationTimeStamp(sample)
      let duration = CMSampleBufferGetDuration(sample)
      let end = duration.isNumeric ? CMTimeAdd(pts, duration) : pts
      normalSupply = .init(
        epoch: epoch, revision: revision,
        end: supply.map { CMTimeMaximum($0.end, end) } ?? end,
        recoveryAt: supply?.recoveryAt)
    case .backpressure:
      guard let supply, physicalFlush == nil, backend.normalVideoState == .available else { return }
      let clock = backend.currentTime
      guard clock.isNumeric, supply.end.isNumeric, CMTimeCompare(clock, supply.end) >= 0 else {
        return
      }
      if let recovery = supply.recoveryAt,
        CMTimeCompare(clock, CMTimeAdd(recovery, Self.normalStarvationLimit)) < 0
      {
        return
      }
      if CMTimeCompare(clock, CMTimeAdd(supply.end, Self.normalStarvationLimit)) < 0 {
        // Recover early only when the refused frame could be displayed right now.
        let pts = CMSampleBufferGetPresentationTimeStamp(sample)
        let end = CMTimeAdd(pts, CMSampleBufferGetDuration(sample))
        guard pts.isNumeric, end.isNumeric, CMTimeCompare(pts, clock) <= 0,
          CMTimeCompare(clock, end) < 0, backend.clockIsRunning
        else { return }
      }
      publishRecovery(result, sample: sample, epoch: epoch, revision: revision, force: true)
      normalSupply?.recoveryAt = clock
      flushStarvedNormalVideo()
    case .failed, .stale: break
    }
  }
  /// The renderer can keep reporting not ready with its queue empty and no error, until a
  /// flush. Nothing is queued to lose, and the displayed image stays until the next frame.
  private func flushStarvedNormalVideo() {
    let serial = videoFlushSerial
    let global = revision
    videoBlocked = true
    let task = Task { @OutputActor [backend] in
      await backend.flushVideo(output: .normal, preservingDisplayedImage: true)
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    Task { @OutputActor [weak self] in
      let success = await task.value
      guard let self else { return }
      if self.physicalFlush?.id == flushID { self.physicalFlush = nil }
      if serial == self.videoFlushSerial { self.videoBlocked = false }
      if !success, global == self.revision { self.continuation.yield(.failed(code: -1)) }
    }
  }
  private var pipAttachment: Task<Bool, Never>?
  private var pipAttachmentID: UUID?
  private var pipRendererID: UUID?
  private var pipBinding: UUID?
  private var pipRecovery: (scope: PictureInPictureRendererScope, task: Task<Bool, Never>)?
  private var pipRecoveryEligible = false
  private var pipActivityRevision: UInt64 = 0
  var pictureInPictureSeedResetStamp: PictureInPictureSeedResetStamp {
    .init(
      revision: revision, videoFlush: videoFlushSerial,
      pipFlush: pipFlushSerial, attachment: pipRendererID)
  }
  func enqueuePreparedPictureInPicture(
    _ sample: CMSampleBuffer, epoch: UInt64,
    revision: UInt64, resetStamp: PictureInPictureSeedResetStamp
  ) -> EnqueueResult {
    guard resetStamp == pictureInPictureSeedResetStamp else { return .stale }
    return enqueueVideo(sample, output: .pictureInPicture, epoch: epoch, revision: revision)
  }
  func setPictureInPictureRecoveryEligible(_ eligible: Bool, binding: UUID) {
    guard pipBinding == binding else { return }
    if pipRecoveryEligible != eligible {
      pipActivityRevision &+= 1
      pipRecoveryEligible = eligible
    }
  }
  var pictureInPictureVideoRequiresFlush: Bool {
    backend.pictureInPictureVideoState == .requiresFlush
  }
  func pictureInPictureRendererScope(binding: UUID) -> PictureInPictureRendererScope? {
    guard pipAttachment == nil, pipRecoveryEligible, pipBinding == binding,
      let attachment = pipRendererID
    else { return nil }
    return .init(
      binding: binding, attachment: attachment, revision: revision,
      epoch: videoEpoch, selection: videoSelectionRevision, videoFlush: videoFlushSerial,
      activity: pipActivityRevision)
  }
  private func owns(_ scope: PictureInPictureRendererScope) -> Bool {
    pipAttachment == nil && pipRecoveryEligible && pipActivityRevision == scope.activity
      && pipBinding == scope.binding && pipRendererID == scope.attachment
      && revision == scope.revision && videoEpoch == scope.epoch
      && videoSelectionRevision == scope.selection && videoFlushSerial == scope.videoFlush
  }
  func attachPictureInPicture(_ handle: VideoRendererHandle?, binding: UUID?) async -> Bool {
    let earlier = pipAttachment
    let physical = physicalFlush?.task
    let id = UUID()
    pipAttachmentID = id
    pipRendererID = handle == nil ? nil : id
    pipBinding = binding
    pipRecoveryEligible = false
    pipActivityRevision &+= 1
    pipBlocked = true
    pipFlushSerial &+= 1
    let task = Task { @OutputActor [weak self, backend] in
      if let earlier { _ = await earlier.value }
      if let physical { _ = await physical.value }
      guard self?.pipAttachmentID == id else { return false }
      return await backend.attachPictureInPicture(handle)
    }
    pipAttachment = task
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let result = await task.value
    guard pipAttachmentID == id else { return false }
    pipAttachment = nil
    pipAttachmentID = nil
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    pipBlocked = !result || backend.pictureInPictureVideoState == .requiresFlush
    return result
  }
  func preparePictureInPictureRecoveryImage(
    _ image: PictureInPictureRecoveryImage,
    scope: PictureInPictureRendererScope
  ) -> PictureInPictureRecoveryImage? {
    guard owns(scope) else { return nil }
    let sample: CMSampleBuffer
    switch image {
    case .raw(let source): sample = source.sample
    case .composed(let video): sample = video.sample
    }
    var copied: CMSampleBuffer?
    guard
      CMSampleBufferCreateCopy(
        allocator: nil, sampleBuffer: sample,
        sampleBufferOut: &copied) == noErr, let copied
    else { return nil }
    if let attachments = CMSampleBufferGetSampleAttachmentsArray(
      copied,
      createIfNecessary: true) as? [NSMutableDictionary]
    {
      attachments.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
    }
    switch image {
    case .raw(let source):
      let observed = ObservedVideo(
        pixelBuffer: source.pixelBuffer, sample: copied,
        identity: source.identity, output: source.output, stamp: source.videoObservation)
      return .raw(
        DisplayImageSource(
          sample: copied, pixelBuffer: source.pixelBuffer,
          observed: observed, captions: source.captions,
          captionObservation: source.captionObservation,
          lease: source.lease))
    case .composed(let video):
      return .composed(
        CompositedVideo(
          sample: copied, identity: video.identity,
          captions: video.captions, gpuSeconds: video.gpuSeconds, textures: video.textures))
    }
  }
  func enqueuePictureInPictureRecoverySeed(
    _ image: PictureInPictureRecoveryImage,
    scope: PictureInPictureRendererScope
  ) -> EnqueueResult {
    switch image {
    case .raw(let source): return enqueuePictureInPictureRecoverySeed(source.sample, scope: scope)
    case .composed(let video):
      return enqueuePictureInPictureRecoverySeed(video.sample, scope: scope)
    }
  }
  func enqueuePictureInPictureRecoverySeed(
    _ sample: CMSampleBuffer,
    scope: PictureInPictureRendererScope
  ) -> EnqueueResult {
    guard owns(scope) else { return .stale }
    return enqueueVideo(
      sample, output: .pictureInPicture, epoch: scope.epoch,
      revision: scope.selection)
  }
  func recoverPictureInPicture(_ scope: PictureInPictureRendererScope) async -> Bool {
    guard owns(scope) else { return false }
    if let recovery = pipRecovery, recovery.scope == scope { return await recovery.task.value }
    guard backend.pictureInPictureVideoState == .requiresFlush else {
      return backend.pictureInPictureVideoState == .available
    }
    pipBlocked = true
    pipFlushSerial &+= 1
    let serial = pipFlushSerial
    let earlier = physicalFlush?.task
    let task = Task { @OutputActor [weak self, backend] in
      if let earlier { _ = await earlier.value }
      guard let self, self.owns(scope), self.pipFlushSerial == serial else { return false }
      guard backend.pictureInPictureVideoState == .requiresFlush else {
        return backend.pictureInPictureVideoState == .available
      }
      let flushed = await backend.flushVideo(
        output: .pictureInPicture, preservingDisplayedImage: false)
      return flushed && self.owns(scope) && self.pipFlushSerial == serial
        && backend.pictureInPictureVideoState == .available
    }
    pipRecovery = (scope, task)
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let result = await task.value
    if pipRecovery?.scope == scope { pipRecovery = nil }
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    guard owns(scope), pipFlushSerial == serial else { return false }
    pipBlocked = !result
    return result
  }
  func flushPictureInPicture() async -> Bool {
    pipFlushSerial &+= 1
    let serial = pipFlushSerial
    let request = revision
    let attachment = pipRendererID
    let selection = videoSelectionRevision
    let videoSerial = videoFlushSerial
    pipBlocked = true
    let earlier = physicalFlush?.task
    let task = Task { @OutputActor [weak self, backend] in
      if let earlier { _ = await earlier.value }
      guard let self, self.pipFlushSerial == serial, self.revision == request,
        self.pipRendererID == attachment, self.videoSelectionRevision == selection,
        self.videoFlushSerial == videoSerial
      else { return false }
      return await backend.flushVideo(output: .pictureInPicture, preservingDisplayedImage: false)
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let success = await task.value
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    guard serial == pipFlushSerial, request == revision, attachment == pipRendererID,
      selection == videoSelectionRevision, videoSerial == videoFlushSerial
    else { return false }
    pipBlocked = !success || backend.pictureInPictureVideoState == .requiresFlush
    return success
  }
  func enqueueAudio(
    _ sample: CMSampleBuffer, epoch: UInt64, revision: UInt64 = 0,
    maxCopyBytes: Int = 32 * 1024 * 1024
  )
    -> EnqueueResult
  {
    guard !failed else { return .failed }
    guard !blocked, !routeBlocked else { return .backpressure }
    guard epoch == audioEpoch else { return .stale }
    guard revision == audioSelectionRevision else { return .stale }
    var transformed: Unmanaged<CMSampleBuffer>?
    var nonfinite: UInt64 = 0
    let status = kirino_apple_audio_copy_with_gain(
      sample, gain, max(0, maxCopyBytes), &transformed, &nonfinite)
    guard status == KIRINO_OK, let transformed else {
      return .failed
    }
    let copy = transformed.takeRetainedValue()
    let result = backend.enqueueAudio(copy)
    if result == .accepted { nonfiniteAudioSamples &+= nonfinite }
    return result
  }
  @discardableResult func flushVideo(
    keepingClock: Bool, revision selection: UInt64 = 0, preservingFrozen: Bool = false
  ) async
    -> Bool
  {
    videoFlushSerial &+= 1
    let serial = videoFlushSerial
    let global = revision
    let activitySerial = normalActivitySerial
    let pipSerial = pipFlushSerial
    let attachment = pipRendererID
    videoSelectionRevision = selection
    videoBlocked = true
    normalSupply = nil
    if !keepingClock { backend.setRate(0, at: .invalid) }
    let earlier = physicalFlush?.task
    let preserve = preservingFrozen && frozen != nil
    let task = Task { @OutputActor [backend] in
      if let earlier { _ = await earlier.value }
      let normal = await backend.flushVideo(output: .normal, preservingDisplayedImage: preserve)
      let pip = await backend.flushVideo(output: .pictureInPicture, preservingDisplayedImage: false)
      return normal && pip
    }
    let flushID = UUID()
    physicalFlush = (flushID, task)
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    let result = await task.value
    guard serial == videoFlushSerial, global == revision else { return false }
    if physicalFlush?.id == flushID { physicalFlush = nil }
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    videoBlocked = false
    if activitySerial == normalActivitySerial {
      normalActivityReady =
        result && normalActivity.activity == .active
        && backend.normalVideoState == .available
    }
    if pipSerial == pipFlushSerial, attachment == pipRendererID, pipAttachment == nil {
      pipBlocked = !result || backend.pictureInPictureVideoState == .requiresFlush
    }
    if !result { continuation.yield(.failed(code: -1)) }
    return result
  }
  func flushAudio(revision: UInt64) {
    audioSelectionRevision = revision
    backend.flushAudio()
  }
  func setVolume(_ volume: Float, muted: Bool) {
    precondition(volume.isFinite && (0...2).contains(volume))
    gain = volume
    backend.setVolume(1, muted: muted)
  }
  private func receive(_ event: OutputEvent) {
    #if DEBUG
      publishDiagnostic(force: true)
    #endif
    if event == .normalVideoRequiresFlush {
      guard backend.normalVideoState == .requiresFlush else { return }
      normalActivityReady = false
      continuation.yield(event)
      return
    }
    if event == .pictureInPictureVideoRequiresFlush {
      guard backend.pictureInPictureVideoState == .requiresFlush else { return }
      pipBlocked = true
      continuation.yield(event)
      return
    }
    if managedAudioRoutes, event == .routeChanged {
      continuation.yield(event)
      return
    }
    revision &+= 1  // invalidate an in-flight flush before its completion can reopen supply
    switch event {
    case .automaticFlush, .routeChanged:
      blocked = true
      backend.setRate(0, at: .invalid)
    case .normalVideoRequiresFlush, .pictureInPictureVideoRequiresFlush: break
    case .failed:
      failed = true
      blocked = true
      backend.setRate(0, at: .invalid)
    }
    continuation.yield(event)
  }
}
