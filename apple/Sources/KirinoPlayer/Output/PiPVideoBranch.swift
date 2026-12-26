// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

actor PiPVideoBranch {
  enum OfferOrder: Equatable, Sendable { case latest, ordered }
  enum OfferResult: Equatable, Sendable { case admitted, backpressure, stale }
  private final class Job: @unchecked Sendable {
    var media: OwnedMedia?
    var ownedSource: DisplayImageSource?
    let identity: PresentationIdentity
    let plan: PiPCaptionPlan
    let selection: UInt64
    let stationary: Bool
    let clockProof: NativeClockProof?
    let formatID: UInt64
    let ordered: Bool
    init(
      _ media: OwnedMedia, identity: PresentationIdentity, plan: PiPCaptionPlan,
      stationary: Bool = false, ordered: Bool = false
    ) {
      self.ordered = ordered
      self.stationary = stationary
      clockProof = media.clockProof
      formatID = media.formatID
      selection = media.videoRevision
      self.media = media
      self.identity = identity
      self.plan = plan
    }
    init(
      source: DisplayImageSource, identity: PresentationIdentity, plan: PiPCaptionPlan,
      selection: UInt64, stationary: Bool = false, clockProof: NativeClockProof? = nil,
      formatID: UInt64 = 0
    ) {
      ordered = false
      self.clockProof = clockProof
      self.formatID = formatID
      self.stationary = stationary
      ownedSource = source
      self.identity = identity
      self.plan = plan
      self.selection = selection
    }
    /// Without burned-in captions nothing writes to the picture, so the decoded buffer is
    /// shared rather than copied; its bytes stay with the decoder's own budget.
    func copy(budget: PresentationBudget, borrowing: Bool) throws -> DisplayImageSource {
      if let ownedSource {
        self.ownedSource = nil
        return ownedSource
      }
      guard let media, let pixel = CMSampleBufferGetImageBuffer(media.sample) else {
        throw ImageCaptureFailure.unsupportedPixelFormat
      }
      defer {
        media.releasePiPStaging()
        self.media = nil
      }
      let observed = ObservedVideo(
        pixelBuffer: pixel, sample: media.sample,
        identity: identity, output: .pictureInPicture,
        stamp: VideoObservationStamp(revision: 0, uptimeNanoseconds: 0))
      if borrowing {
        return DisplayImageSource(
          sample: media.sample, pixelBuffer: pixel, observed: observed, captions: nil,
          captionObservation: nil, lease: try budget.reserveBorrowed())
      }
      return try ImageCapture.copy(observed, captions: nil, budget: budget)
    }
    deinit { media?.releasePiPStaging() }
  }
  private struct Frame: Sendable {
    let source: DisplayImageSource
    let clockProof: NativeClockProof?
    let formatID: UInt64
    let video: CompositedVideo
    let results: [CaptionRenderResult]
    let selection: UInt64
    let stationary: Bool
    let captionsEnabled: Bool
    var surface: UInt32? {
      CMSampleBufferGetImageBuffer(video.sample)
        .flatMap { CVPixelBufferGetIOSurface($0)?.takeUnretainedValue() }
        .map { IOSurfaceGetID($0) }
    }
  }
  struct Usage: Sendable {
    let running, pending, retained, yuvBytes, peakYUVBytes, gpuBytes, peakGPUBytes, dropped: Int
  }
  private let output: AppleOutput
  private let captions: CaptionCoordinator
  private let budget: PresentationBudget
  private let limits: PlaybackLimits
  private let composer: @Sendable (PresentationBudget) async throws -> YUVCaptionCompositor
  private let capacity: @Sendable (Bool) async -> Void
  private let failureChanged: @Sendable () async -> Void
  private var compositor: YUVCaptionCompositor?
  private var active = false
  private var revision: UInt64 = 0
  private var scope: PresentationScope?
  private var running: [UUID: Task<Void, Never>] = [:]
  private var ready: [UUID: Frame] = [:]
  private var pending: Job?
  private var planning: (id: UUID, ordered: Bool)?
  private var history: [Frame] = []
  private var frozen: Frame?
  private var frozenCaption: AppliedCaptionSnapshot?
  private var frozenStamp: VideoObservationStamp?
  private var nativeTarget: CaptionTarget?
  private var lastOffered: VideoSampleIdentity?
  private var confirmed: PresentationIdentity?
  private var dropped = 0
  /// A waiting PiP window reads this only when told, so every change is reported.
  private(set) var lastFailure: PictureInPictureFailure? {
    didSet {
      guard lastFailure != oldValue else { return }
      Task { [failureChanged] in await failureChanged() }
    }
  }
  private var pumping = false
  private var lastEnqueued = CMTime.invalid
  private var displayedSurface: UInt32?
  private(set) var submittedEnd = CMTime.invalid
  private let traceEnabled = ProcessInfo.processInfo.environment["KIRINO_PIP_TRACE"] == "1"
  private var traceActivation: UUID?
  private var traceOffersRemaining = 0
  private var traceJobsRemaining = 0
  private var traceDiscardsRemaining = 0
  private var traceRefusalsRemaining = 0
  private var traceAcceptedRemaining = 0
  private var traceObservedRemaining = 0
  private var traceLastObserved: PresentationIdentity?
  private func traceHandover(
    _ event: String, activation: UUID? = nil,
    pts: CMTime = .invalid, clock: CMTime = .invalid,
    detail: String = ""
  ) {
    guard traceEnabled else { return }
    let age = clock.isNumeric && pts.isNumeric ? CMTimeGetSeconds(CMTimeSubtract(clock, pts)) : .nan
    print(
      "[Kirino PiP Handover] t=\(Date().timeIntervalSince1970) activation=\((activation ?? traceActivation).map { $0.uuidString } ?? "none") revision=\(revision) event=\(event) pts=\(CMTimeGetSeconds(pts)) clock=\(CMTimeGetSeconds(clock)) age=\(age) active=\(active) \(detail)"
    )
  }
  init(
    output: AppleOutput, captions: CaptionCoordinator,
    limits: PlaybackLimits = PlaybackLimits(),
    composer: @escaping @Sendable (PresentationBudget) async throws -> YUVCaptionCompositor = {
      try await YUVCaptionCompositor.make(outputBudget: $0)
    }, capacity: @escaping @Sendable (Bool) async -> Void = { _ in },
    failureChanged: @escaping @Sendable () async -> Void = {}
  ) {
    self.limits = limits
    budget = PresentationBudget(maxOwners: 32, maxBytes: limits.maxPiPYUVBytes)
    self.output = output
    self.captions = captions
    self.composer = composer
    self.capacity = capacity
    self.failureChanged = failureChanged
  }
  private var prepared = false
  private var rendererRecovery: UUID?
  private var seed: DisplayImageSource?
  private var seedResetStamp: PictureInPictureSeedResetStamp?
  private var seedFormatID: UInt64?
  private var seedSelection: UInt64?
  private var seedProof: NativeClockProof?
  private var seedCaption: AppliedCaptionSnapshot?
  private var seedStationary = false
  /// False shows PiP video without captions: no raster, composition or copy per frame.
  private(set) var burnsCaptions = true
  func setBurnsCaptions(_ value: Bool) { burnsCaptions = value }
  func setPrepared(_ value: Bool) async {
    guard prepared != value else { return }
    prepared = value
    if !value {
      seed = nil
      seedResetStamp = nil
      seedFormatID = nil
      seedSelection = nil
      seedProof = nil
      seedCaption = nil
      seedStationary = false
      _ = await output.flushPictureInPicture()
    }
  }
  static let maximumWidth = 3840
  static let maximumHeight = 2160
  private static let minimumBurnInHeight = 720
  /// PiP shows video up to 3840×2160. Larger video is refused rather than reduced.
  static func supports(_ pixel: CVPixelBuffer) -> Bool {
    CVPixelBufferGetWidth(pixel) <= maximumWidth && CVPixelBufferGetHeight(pixel) <= maximumHeight
  }
  func offerSeed(_ media: OwnedMedia, scope: PresentationScope, stationary: Bool = false) async {
    defer { media.releasePiPStaging() }
    guard rendererRecovery == nil, prepared, !active, media.kind == .video,
      media.workerGeneration == scope.generation, media.trackID.sourceID == scope.sourceID,
      let pixel = CMSampleBufferGetImageBuffer(media.sample), let sampleID = media.sampleID
    else { return }
    guard Self.supports(pixel) else {
      lastFailure = .notSupported
      return
    }
    if lastFailure == .notSupported { lastFailure = nil }
    let token = revision
    var resetStamp = await output.pictureInPictureSeedResetStamp
    guard token == revision, prepared, !active, rendererRecovery == nil else { return }
    if let seed {
      let rendererWasReset = seedResetStamp != resetStamp
      if !rendererWasReset {
        let sameSelection =
          seed.identity.scope == scope && seed.identity.nativeEpoch == media.nativeEpoch
          && seed.identity.trackID == media.trackID && seedSelection == media.videoRevision
        if stationary, sameSelection {
          seedStationary = true
          return
        }
        if !stationary { seedStationary = false }
        guard
          !sameSelection || seedFormatID != media.formatID
            || CaptionVideoGeometry.read(seed.sample) != media.captionGeometry
        else { return }
      }
      self.seed = nil
      seedResetStamp = nil
      seedFormatID = nil
      if !rendererWasReset {
        _ = await output.flushPictureInPicture()
        resetStamp = await output.pictureInPictureSeedResetStamp
        guard token == revision, prepared, !active, rendererRecovery == nil, self.seed == nil else {
          return
        }
      }
    }
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch,
      sampleID: sampleID, trackID: media.trackID,
      pts: .init(CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: .init(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    do {
      // One uncomposited owned seed, charged to the existing PiP YUV budget.
      let copy = try ImageCapture.copy(
        .init(
          pixelBuffer: pixel, sample: media.sample,
          identity: identity, output: .pictureInPicture,
          stamp: .init(revision: 0, uptimeNanoseconds: 0)), captions: nil, budget: budget)
      if let attachments = CMSampleBufferGetSampleAttachmentsArray(
        copy.sample, createIfNecessary: true) as? [NSMutableDictionary]
      {
        attachments.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
      }
      guard token == revision, prepared, !active, seed == nil else { return }
      seed = copy
      seedResetStamp = resetStamp
      self.scope = scope
      seedFormatID = media.formatID
      seedSelection = media.videoRevision
      seedProof = media.clockProof
      seedCaption = nil
      seedStationary = stationary
      let result = await output.enqueuePreparedPictureInPicture(
        copy.sample, epoch: scope.epoch,
        revision: media.videoRevision, resetStamp: resetStamp)
      traceHandover(
        "preparedSeedEnqueue", pts: identity.pts.cmTime,
        detail: "result=\(result) epoch=\(scope.epoch)")
      guard token == revision, prepared, !active, seed === copy,
        seedResetStamp == resetStamp
      else { return }
      if result != .accepted {
        seed = nil
        seedResetStamp = nil
      }
    } catch { lastFailure = Self.failure(error) }
  }
  func recoverRenderer(
    _ renderer: PictureInPictureRendererScope, at clock: CMTime,
    scope: PresentationScope, media: OwnedMedia?, stationary: Bool,
    allowingFrozen: Bool
  ) async -> Bool {
    let before = revision
    let fallback = await inlineSeed(
      at: clock, scope: scope, allowingFrozen: allowingFrozen,
      stationary: stationary)
    guard before == revision, prepared || active else { return false }
    let source: DisplayImageSource?
    let proof: NativeClockProof?
    let format: UInt64
    if let media, let pixel = CMSampleBufferGetImageBuffer(media.sample),
      let sampleID = media.sampleID
    {
      let identity = PresentationIdentity(
        scope: scope, nativeEpoch: media.nativeEpoch,
        sampleID: sampleID, trackID: media.trackID,
        pts: .init(CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
        duration: .init(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
      if fallback?.identity == identity {
        source = fallback
      } else {
        do {
          source = try ImageCapture.copy(
            .init(
              pixelBuffer: pixel, sample: media.sample,
              identity: identity, output: .pictureInPicture,
              stamp: .init(revision: 0, uptimeNanoseconds: 0)), captions: nil, budget: budget)
        } catch {
          lastFailure = Self.failure(error)
          return false
        }
      }
      proof = media.clockProof
      format = media.formatID
    } else {
      source = fallback
      proof = fallback.flatMap { clockProof(for: $0.identity) }
      format = seedFormatID ?? 0
    }
    let retainedFrozen =
      allowingFrozen && frozen?.source.identity.scope.sourceID == scope.sourceID ? frozen : nil
    let retainedCaption = allowingFrozen ? seedCaption ?? frozenCaption : nil
    let id = UUID()
    await clear(preservingFrozen: retainedFrozen != nil, recovery: id)
    let token = before &+ 1
    defer { if rendererRecovery == id { rendererRecovery = nil } }
    func current() -> Bool {
      !Task.isCancelled && rendererRecovery == id && revision == token && (prepared || active)
    }
    guard current() else { return false }
    await captions.suspendVideoOutput()
    guard current(), await output.recoverPictureInPicture(renderer), current() else { return false }
    guard let source else { return true }
    let image: PictureInPictureRecoveryImage
    if active, let retainedFrozen {
      image = .composed(retainedFrozen.video)
    } else {
      image = .raw(source)
    }
    guard let submitted = await output.preparePictureInPictureRecoveryImage(image, scope: renderer),
      current()
    else { return false }
    let displayedFrozen =
      retainedFrozen != nil
      || (allowingFrozen
        && retainedCaption?.identity == source.identity && (retainedCaption?.sequence ?? 0) > 0)
    let resetStamp = await output.pictureInPictureSeedResetStamp
    let deadline = ContinuousClock.now + .seconds(1)
    while current(), .now < deadline {
      let position = await output.currentTime
      guard current() else { return false }
      let pts = source.identity.pts.cmTime
      let end = CMTimeAdd(pts, source.identity.duration.cmTime)
      guard pts.isNumeric, position.isNumeric,
        displayedFrozen
          || (CMTimeCompare(pts, position) <= 0
            && (stationary || (end.isNumeric && CMTimeCompare(position, end) < 0)))
      else { return false }
      let result = await output.enqueuePictureInPictureRecoverySeed(submitted, scope: renderer)
      guard current() else { return false }
      switch result {
      case .accepted:
        seed = source
        seedResetStamp = resetStamp
        self.scope = scope
        seedSelection = renderer.selection
        seedFormatID = format
        seedProof = proof
        seedCaption = retainedCaption
        seedStationary = stationary
        return true
      case .stale, .failed: return false
      case .backpressure:
        do { try await Task.sleep(for: .milliseconds(10)) } catch { return false }
      }
    }
    return false
  }
  func recomposeRecoverySeed(
    scope: PresentationScope, captionScope: CaptionScope,
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, videoRevision: UInt64,
    stationary: Bool
  ) async {
    guard rendererRecovery == nil, active, let source = seed,
      source.identity.scope == scope, seedSelection == videoRevision
    else { return }
    let token = revision
    let target: CaptionTarget
    do { target = try captionTarget(source.pixelBuffer) } catch {
      lastFailure = Self.failure(error)
      return
    }
    let plan = await captions.videoPlan(
      timeline: timeline, catalog: catalog,
      identity: source.identity, scope: captionScope, target: target)
    guard token == revision, rendererRecovery == nil, active,
      seed?.identity == source.identity, seedSelection == videoRevision
    else { return }
    nativeTarget = target
    pending = Job(
      source: source, identity: source.identity, plan: plan,
      selection: videoRevision, stationary: stationary, clockProof: seedProof,
      formatID: seedFormatID ?? 0)
    lastOffered = source.identity.sampleID
    launch()
  }
  func setEnabled(_ enabled: Bool) async {
    let token = revision
    let wasActive = active
    let traceSeedPTS = seed?.identity.pts.cmTime ?? .invalid
    active = enabled
    if traceEnabled, enabled, !wasActive {
      traceActivation = UUID()
      traceOffersRemaining = 3
      traceJobsRemaining = 3
      traceDiscardsRemaining = 3
      traceRefusalsRemaining = 3
      traceAcceptedRemaining = 3
      traceObservedRemaining = 3
      traceLastObserved = nil
      traceHandover(
        "enableBegin", pts: traceSeedPTS,
        detail: "seed=\(seed != nil) stationary=\(seedStationary)")
    }
    if traceEnabled, !enabled, wasActive { traceHandover("disabled") }
    if !enabled {
      let fallback = seed
      let fallbackProof = seedProof
      let fallbackCaption = seedCaption
      let fallbackFormat = seedFormatID
      let fallbackSelection = seedSelection
      let fallbackStationary = seedStationary
      let retained = prepared ? await observedFrame() : nil
      let paused =
        prepared ? await output.observePresentation(output: .pictureInPicture).rate == 0 : false
      guard token == revision, !active else { return }
      let receipt: AppliedCaptionSnapshot?
      if let frozenCaption {
        receipt = frozenCaption
      } else if let retained {
        receipt = await confirm(retained.0)
      } else {
        receipt = nil
      }
      guard token == revision, !active else { return }
      await clear()
      let cleared = revision
      _ = await output.flushPictureInPicture()
      guard cleared == revision, !active else { return }
      compositor = nil
      await captions.suspendVideoOutput()
      guard cleared == revision, !active else { return }
      if prepared {
        // One raw seed survives even if stop races the first compositing job.
        let source = retained?.0.source ?? fallback
        seed = source
        self.scope = source?.identity.scope
        seedSelection = retained?.0.selection ?? fallbackSelection
        seedFormatID = retained?.0.formatID ?? fallbackFormat
        seedProof = retained?.0.clockProof ?? fallbackProof
        seedCaption = (receipt ?? fallbackCaption)?.activity(
          .init(activity: .suspended, routeRevision: cleared))
        seedStationary =
          retained.map { $0.0.stationary || $0.1.rate == 0 } ?? (fallbackStationary || paused)
        let epoch = await output.videoEpoch
        guard cleared == revision, prepared, !active else { return }
        if let source, let selection = seedSelection {
          let resetStamp = await output.pictureInPictureSeedResetStamp
          guard cleared == revision, prepared, !active, seed === source else { return }
          let result = await output.enqueuePreparedPictureInPicture(
            source.sample,
            epoch: epoch, revision: selection, resetStamp: resetStamp)
          guard cleared == revision, prepared, !active, seed === source else { return }
          if result == .accepted { seedResetStamp = resetStamp }
        }
      }
    }
    await capacity(enabled)
    if traceEnabled, enabled, !wasActive {
      let clock = await output.currentTime
      traceHandover("enableCapacityReady", pts: traceSeedPTS, clock: clock)
    }
  }
  func invalidate(beforeGeneration: UInt64, preservingDisplayed: Bool = false) async {
    guard scope == nil || scope!.generation < beforeGeneration else { return }
    if preservingDisplayed, frozen == nil { await freeze() }
    await clear(preservingFrozen: preservingDisplayed)
  }
  var hasFrozen: Bool { frozen != nil }
  func reset() async { await clear() }
  func freeze() async {
    let token = revision
    guard let (frame, observed) = await observedFrame(), token == revision else { return }
    frozen = frame
    frozenStamp = observed.stamp
    let receipt = await confirm(frame)
    guard token == revision, frozen?.video.identity == frame.video.identity else { return }
    frozenCaption = receipt
  }
  func configurationChanged() async {
    await clear()
    _ = await output.flushPictureInPicture()
    await capacity(active)
  }
  private func clear(preservingFrozen: Bool = false, recovery: UUID? = nil) async {
    revision &+= 1
    rendererRecovery = recovery
    seed = nil
    seedResetStamp = nil
    seedFormatID = nil
    seedSelection = nil
    seedProof = nil
    seedCaption = nil
    seedStationary = false
    pending = nil
    for id in ready.keys { running[id] = nil }
    ready.removeAll()
    history.removeAll()
    for task in running.values { task.cancel() }
    // Running jobs remain charged until their noncancelable GPU work completes.
    scope = nil
    lastOffered = nil
    confirmed = nil
    lastEnqueued = .invalid
    submittedEnd = .invalid
    displayedSurface = nil
    if !preservingFrozen {
      frozen = nil
      frozenCaption = nil
      frozenStamp = nil
    }
    lastFailure = nil
    planning = nil
    await capacity(active && running.count < limits.maxPiPInFlight)
  }
  @discardableResult func offer(
    _ media: OwnedMedia, scope: PresentationScope, captionScope: CaptionScope,
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, stationary: Bool = false,
    order: OfferOrder = .latest
  ) async -> OfferResult {
    guard active, OutputSamples.canPresentInPictureInPicture(media, scope: scope),
      let sampleID = media.sampleID,
      let pixel = CMSampleBufferGetImageBuffer(media.sample)
    else {
      media.releasePiPStaging()
      return .stale
    }
    guard rendererRecovery == nil else { return .backpressure }
    guard Self.supports(pixel) else {
      media.releasePiPStaging()
      lastFailure = .notSupported
      return .stale
    }
    if lastFailure == .notSupported { lastFailure = nil }
    if self.scope != scope {
      await clear()
      self.scope = scope
    }
    guard sampleID != lastOffered else {
      media.releasePiPStaging()
      return .admitted
    }
    if order == .ordered, pending != nil || planning != nil { return .backpressure }
    if pending?.ordered == true || planning?.ordered == true { return .backpressure }
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch,
      sampleID: sampleID, trackID: media.trackID,
      pts: PlaybackTime(
        CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    if traceEnabled, traceOffersRemaining > 0 {
      traceOffersRemaining -= 1
      traceHandover(
        "offer", pts: identity.pts.cmTime,
        detail: "sample=\(sampleID) epoch=\(scope.epoch) stationary=\(stationary)")
    }
    let target: CaptionTarget
    do {
      target = try captionTarget(pixel)
    } catch {
      media.releasePiPStaging()
      lastFailure = Self.failure(error)
      return .stale
    }
    if let previous = nativeTarget, previous != target {
      await clear()
      self.scope = scope
      _ = await output.flushPictureInPicture()
    }
    nativeTarget = target
    let token = revision
    let reservation = UUID()
    planning = (reservation, order == .ordered)
    defer { if planning?.id == reservation { planning = nil } }
    let plan = await captions.videoPlan(
      timeline: timeline, catalog: catalog, identity: identity,
      scope: captionScope, target: target)
    guard token == revision, active, self.scope == scope, planning?.id == reservation else {
      media.releasePiPStaging()
      return .stale
    }
    if order == .ordered, pending != nil { return .backpressure }
    if pending?.ordered == true { return .backpressure }
    if pending != nil { dropped += 1 }
    lastOffered = sampleID
    let job = Job(
      media, identity: identity, plan: plan, stationary: stationary,
      ordered: order == .ordered)
    if !burnsCaptions {
      // Without captions there is nothing to raster or composite, and a job's task and
      // actor hops cost more than the frame interval on a phone: present it now. The
      // planning reservation, released on return, keeps the next offer from
      // overtaking this frame while it is enqueued.
      await presentUncomposited(job, token: token)
      return token == revision && active && self.scope == scope ? .admitted : .stale
    }
    planning = nil
    pending = job
    launch()
    await capacity(running.count < limits.maxPiPInFlight || pending == nil)
    return token == revision && active && self.scope == scope ? .admitted : .stale
  }
  private func presentUncomposited(_ job: Job, token: UInt64) async {
    do {
      let source = try job.copy(budget: budget, borrowing: true)
      let receipt = AppliedCaptionSnapshot(
        scope: job.plan.results[0].key.scope, sequence: 0, results: job.plan.results,
        position: job.identity.pts, output: .pictureInPicture, identity: job.identity)
      let sample = try YUVCaptionCompositor.share(source.sample, pixel: source.pixelBuffer)
      if job.stationary,
        let array = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: true)
          as? [NSMutableDictionary]
      {
        array.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
      }
      if token == revision { lastFailure = nil }
      ready[UUID()] = Frame(
        source: source, clockProof: job.clockProof, formatID: job.formatID,
        video: CompositedVideo(
          sample: sample, identity: job.identity, captions: receipt, gpuSeconds: nil,
          textures: []),
        results: job.plan.results, selection: job.selection, stationary: job.stationary,
        captionsEnabled: false)
      await pump()
    } catch {
      if token == revision { lastFailure = Self.failure(error) }
      dropped += 1
    }
  }
  func recover(
    scope: PresentationScope, captionScope: CaptionScope,
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, videoRevision: UInt64,
    position: CMTime, force: Bool = false, stationary: Bool = false
  ) async {
    guard force || self.scope != scope else { return }
    let scope = stationary ? frozen?.video.identity.scope ?? scope : scope
    let observed = stationary ? await observedFrame()?.0 : nil
    let candidates = (history + Array(ready.values)).filter {
      $0.selection == videoRevision && $0.video.identity.scope.generation == scope.generation
        && (stationary
          || CMTimeCompare(
            CMTimeAdd($0.video.identity.pts.cmTime, $0.video.identity.duration.cmTime),
            position) > 0)
    }.sorted { CMTimeCompare($0.video.identity.pts.cmTime, $1.video.identity.pts.cmTime) < 0 }
      .map(\.source)
    let still = observed?.source ?? frozen?.source ?? candidates.last
    let sources = stationary ? still.map { [$0] } ?? [] : candidates
    let proofFrames = (history + Array(ready.values) + [frozen].compactMap { $0 })
    await clear()
    if force { _ = await output.flushPictureInPicture() }
    self.scope = scope
    let token = revision
    for source in sources {
      guard token == revision, active else { return }
      let old = source.identity
      let identity = PresentationIdentity(
        scope: scope, nativeEpoch: old.nativeEpoch,
        sampleID: old.sampleID, trackID: old.trackID,
        pts: PlaybackTime(old.pts.cmTime, epoch: scope.epoch),
        duration: PlaybackTime(old.duration.cmTime, epoch: scope.epoch))
      let observed = ObservedVideo(
        pixelBuffer: source.pixelBuffer, sample: source.sample,
        identity: identity, output: .pictureInPicture, stamp: source.videoObservation)
      let owned = DisplayImageSource(
        sample: source.sample, pixelBuffer: source.pixelBuffer,
        observed: observed, captions: nil, captionObservation: nil, lease: source.lease)
      let target: CaptionTarget
      do {
        target = try captionTarget(source.pixelBuffer)
      } catch {
        lastFailure = Self.failure(error)
        return
      }
      nativeTarget = target
      let plan = await captions.videoPlan(
        timeline: timeline, catalog: catalog, identity: identity,
        scope: captionScope, target: target)
      guard token == revision else { return }
      if pending != nil { dropped += 1 }
      pending = Job(
        source: owned, identity: identity, plan: plan, selection: videoRevision,
        stationary: stationary,
        clockProof: proofFrames.first { $0.source.identity == source.identity }?.clockProof,
        formatID: proofFrames.first { $0.source.identity == source.identity }?.formatID ?? 0)
      launch()
    }
    await capacity(active && (running.count < limits.maxPiPInFlight || pending == nil))
  }
  private func captionTarget(_ pixel: CVPixelBuffer) throws -> CaptionTarget {
    let (numerator, denominator) = try ImageVideoMetadata.pixelAspectRatio(pixel)
    let width = CVPixelBufferGetWidth(pixel)
    let height = CVPixelBufferGetHeight(pixel)
    // Fix the output size for the whole burn-in interval, including gaps between cues.
    // Round the SAR-adjusted width once, to an even number of luma pixels for 4:2:0.
    let minimum = Self.minimumBurnInHeight
    if burnsCaptions, height < minimum {
      let pairs =
        (Double(width) * Double(numerator) * Double(minimum)
        / (2 * Double(height) * Double(denominator))).rounded()
      guard pairs >= 1, pairs <= Double(Self.maximumWidth / 2) else {
        throw YUVCompositionFailure.resourceLimit
      }
      return CaptionTarget(pixelWidth: Int32(pairs) * 2, pixelHeight: Int32(minimum))
    }
    let layout = try ImageOutputLayout.make(
      width: width, height: height, sarNumerator: numerator, sarDenominator: denominator)
    return CaptionTarget(pixelWidth: Int32(layout.width), pixelHeight: Int32(layout.height))
  }
  private func launch() {
    while active, running.count < limits.maxPiPInFlight, let job = pending {
      pending = nil
      let id = UUID()
      let token = revision
      let tracedActivation: UUID?
      if traceEnabled, traceJobsRemaining > 0 {
        traceJobsRemaining -= 1
        tracedActivation = traceActivation
      } else {
        tracedActivation = nil
      }
      let borrowing = !burnsCaptions
      running[id] = Task { [self, job, budget, captions, composer] in
        do {
          if let tracedActivation {
            traceHandover(
              "copyBegin", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          let source = try await Task.detached {
            try job.copy(budget: budget, borrowing: borrowing)
          }.value
          if let tracedActivation {
            traceHandover(
              "copyEnd", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          try Task.checkCancellation()
          let compositor: YUVCaptionCompositor
          if let current = self.compositor {
            compositor = current
          } else {
            if let tracedActivation {
              traceHandover(
                "composerBegin", activation: tracedActivation, pts: job.identity.pts.cmTime,
                detail: "job=\(id)")
            }
            let made = try await composer(budget)
            if let tracedActivation {
              traceHandover(
                "composerEnd", activation: tracedActivation, pts: job.identity.pts.cmTime,
                detail: "job=\(id)")
            }
            compositor = self.compositor ?? made
            self.compositor = compositor
          }
          if let tracedActivation {
            traceHandover(
              "rasterBegin", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          let results = await captions.renderVideoPlan(job.plan)
          if let tracedActivation {
            traceHandover(
              "rasterEnd", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          guard await captions.videoResultsAreCurrent(results) else {
            throw PlaybackFailure.cancelled
          }
          if let failure = results.compactMap({ $0.failure }).first {
            throw PiPCaptionRasterFailure(failure: failure)
          }
          let receipt = AppliedCaptionSnapshot(
            scope: job.plan.results[0].key.scope,
            sequence: 0, results: results, position: job.identity.pts,
            output: .pictureInPicture, identity: job.identity,
            geometry: .init(target: job.plan.target, presentation: .init()))
          if let tracedActivation {
            traceHandover(
              "composeBegin", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          let video = try await compositor.compose(
            sample: source.sample,
            identity: job.identity, captions: receipt, target: job.plan.target)
          if let tracedActivation {
            traceHandover(
              "composeEnd", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id)")
          }
          if job.stationary {
            if let array = CMSampleBufferGetSampleAttachmentsArray(
              video.sample, createIfNecessary: true) as? [NSMutableDictionary]
            {
              array.first?[kCMSampleAttachmentKey_DisplayImmediately] = true
            }
          }
          if token == revision { lastFailure = nil }
          await completed(
            id, token: token,
            frame: Frame(
              source: source, clockProof: job.clockProof, formatID: job.formatID, video: video,
              results: results,
              selection: job.selection, stationary: job.stationary, captionsEnabled: true
            ))
        } catch {
          if let tracedActivation {
            traceHandover(
              "jobFailed", activation: tracedActivation, pts: job.identity.pts.cmTime,
              detail: "job=\(id) error=\(error)")
          }
          if token == revision { lastFailure = Self.failure(error) }
          await completed(id, token: token, frame: nil)
        }
      }
    }
  }
  private static func failure(_ error: Error) -> PictureInPictureFailure? {
    if error is CancellationError || error as? PlaybackFailure == .cancelled
      || error as? YUVCompositionFailure == .cancelled
    {
      return nil
    }
    if let caption = error as? PiPCaptionRasterFailure {
      return caption.failure == .limit ? .resourceLimit : .startFailed
    }
    // The source copy reserves from the same byte and owner budget as composition.
    if error as? ImageCaptureFailure == .limit || error as? ImageCaptureFailure == .busy {
      return .resourceLimit
    }
    switch error as? YUVCompositionFailure {
    case .unsupportedPixelFormat, .unsupportedColorMetadata: return .unsupportedPixelFormat
    case .resourceLimit: return .resourceLimit
    case .gpuUnavailable: return .notSupported
    default: return .startFailed
    }
  }
  private func completed(_ id: UUID, token: UInt64, frame: Frame?) async {
    guard token == revision, active, let frame else {
      running[id] = nil
      dropped += 1
      launch()
      await capacity(active && (running.count < limits.maxPiPInFlight || pending == nil))
      return
    }
    ready[id] = frame
    await pump()
  }
  func pump() async {
    guard rendererRecovery == nil, active, !pumping else { return }
    pumping = true
    defer { pumping = false }
    if let (frame, observed) = await observedFrame() {
      seed = nil
      seedResetStamp = nil
      seedProof = nil
      seedCaption = nil
      seedFormatID = nil
      seedSelection = nil
      seedStationary = false
      displayedSurface = frame.surface
      let receipt = await confirm(frame)
      if frozen?.video.identity == frame.video.identity {
        frozenCaption = receipt
        frozenStamp = observed.stamp
      }
      let pts = frame.video.identity.pts.cmTime
      history.removeAll { CMTimeCompare($0.video.identity.pts.cmTime, pts) < 0 }
    }
    let token = revision
    let sorted = ready.sorted {
      CMTimeCompare($0.value.video.identity.pts.cmTime, $1.value.video.identity.pts.cmTime)
        < 0
    }
    enqueue: for (id, frame) in sorted {
      guard token == revision else { return }
      let position = await output.currentTime
      guard token == revision else { return }
      let end = CMTimeAdd(
        frame.video.identity.pts.cmTime, frame.video.identity.duration.cmTime)
      let late =
        !frame.stationary && position.isNumeric && end.isNumeric
        && CMTimeCompare(end, position) <= 0
      let current = await captions.videoResultsAreCurrent(frame.results)
      guard token == revision else { return }
      let older =
        lastEnqueued.isNumeric
        && CMTimeCompare(frame.video.identity.pts.cmTime, lastEnqueued) <= 0
      if !current || late || older {
        if traceEnabled, traceDiscardsRemaining > 0 {
          traceDiscardsRemaining -= 1
          traceHandover(
            "discard", pts: frame.video.identity.pts.cmTime, clock: position,
            detail: "current=\(current) late=\(late) older=\(older)")
        }
        finish(id, dropped: true)
        continue
      }
      if await output.videoEpoch < frame.video.identity.scope.epoch { continue }
      let result = await output.enqueueVideo(
        frame.video.sample, output: .pictureInPicture,
        epoch: frame.video.identity.scope.epoch, revision: frame.selection)
      guard token == revision else { return }
      if traceEnabled, result != .accepted, traceRefusalsRemaining > 0 {
        traceRefusalsRemaining -= 1
        traceHandover(
          "enqueueRefused", pts: frame.video.identity.pts.cmTime, clock: position,
          detail: "result=\(result)")
      }
      switch result {
      case .accepted:
        if traceEnabled, traceAcceptedRemaining > 0 {
          traceAcceptedRemaining -= 1
          traceHandover(
            "accepted", pts: frame.video.identity.pts.cmTime, clock: position,
            detail: "epoch=\(frame.video.identity.scope.epoch)")
        }
        lastEnqueued = frame.video.identity.pts.cmTime
        submittedEnd = end
        history.append(frame)
        frozenStamp = nil
        if frame.stationary {
          frozen = frame
          frozenCaption = nil
        } else {
          frozen = nil
          frozenCaption = nil
        }
        while history.count > limits.maxPiPRetainedFrames,
          let remove = history.firstIndex(where: { $0.surface != displayedSurface })
        {
          history.remove(at: remove)
        }
        finish(id, dropped: false)
      // A later frame enqueued now would make this one older than the renderer's last.
      case .backpressure: break enqueue
      case .stale, .failed: finish(id, dropped: true)
      }
    }
    launch()
    await capacity(active && (running.count < limits.maxPiPInFlight || pending == nil))
  }
  private func finish(_ id: UUID, dropped: Bool) {
    ready[id] = nil
    running[id] = nil
    if dropped { self.dropped += 1 }
  }
  private func confirm(_ frame: Frame) async -> AppliedCaptionSnapshot? {
    let token = revision
    if frame.video.identity != confirmed {
      guard await captions.confirmApplied(frame.results, identity: frame.video.identity),
        token == revision
      else { return nil }
      confirmed = frame.video.identity
    }
    let receipt = await captions.information(
      output: .pictureInPicture, scope: frame.video.captions.scope)
    return token == revision && receipt.identity == frame.video.identity ? receipt : nil
  }
  private func observedFrame() async -> (Frame, OutputPresentation)? {
    let observed = await output.observePresentation(output: .pictureInPicture)
    guard !observed.failed, let surface = observed.surfaceID else { return nil }
    let frames = frozen.map { [$0] } ?? history
    let matches = frames.filter { $0.surface == surface }
    guard matches.count == 1 else { return nil }
    if traceEnabled, traceObservedRemaining > 0, traceLastObserved != matches[0].video.identity {
      traceObservedRemaining -= 1
      traceLastObserved = matches[0].video.identity
      traceHandover(
        "observed", pts: matches[0].video.identity.pts.cmTime, clock: observed.clock,
        detail: "epoch=\(matches[0].video.identity.scope.epoch) surface=\(surface)")
    }
    return (matches[0], observed)
  }
  func clockProof(for identity: PresentationIdentity) -> NativeClockProof? {
    if seed?.identity == identity { return seedProof }
    return (history + Array(ready.values) + [frozen].compactMap { $0 })
      .first { $0.video.identity == identity }?.clockProof
  }
  func inlineSeed(
    at clock: CMTime, scope: PresentationScope, allowingFrozen: Bool = false,
    stationary: Bool = false
  ) async -> DisplayImageSource? {
    let token = revision
    let observed = await observedFrame()?.0
    guard token == revision else { return nil }
    if let seed, seed.identity.scope.sourceID == scope.sourceID,
      seed.identity.scope == scope || allowingFrozen && seedStationary
    {
      let end = CMTimeAdd(seed.identity.pts.cmTime, seed.identity.duration.cmTime)
      let displayedFrozen =
        allowingFrozen && seedStationary
        && seedCaption?.identity == seed.identity && (seedCaption?.sequence ?? 0) > 0
      if displayedFrozen
        || (CMTimeCompare(seed.identity.pts.cmTime, clock) <= 0
          && (seedStationary && stationary || CMTimeCompare(clock, end) < 0))
      {
        return seed
      }
    }
    let candidates = [observed, frozen].compactMap { $0 } + history + Array(ready.values)
    return candidates.filter { frame in
      let identity = frame.source.identity
      let end = CMTimeAdd(identity.pts.cmTime, identity.duration.cmTime)
      let frozenMatch =
        allowingFrozen && frame.video.identity == frozen?.video.identity
        && identity.scope.sourceID == scope.sourceID
      return (identity.scope == scope || frozenMatch)
        && (frozenMatch
          || (CMTimeCompare(identity.pts.cmTime, clock) <= 0
            && (frame.stationary && stationary || CMTimeCompare(clock, end) < 0)))
    }.max { CMTimeCompare($0.source.identity.pts.cmTime, $1.source.identity.pts.cmTime) < 0 }?
    .source
  }
  func observation() async -> DisplayObservationResult {
    guard let (frame, observed) = await observedFrame(), let pixel = observed.pixelBuffer else {
      return .unavailable(.noDisplayedVideo)
    }
    return .available(
      ObservedVideo(
        pixelBuffer: pixel, sample: frame.video.sample,
        identity: frame.video.identity, output: .pictureInPicture, stamp: observed.stamp))
  }

  var captureRevision: UInt64 { revision }

  func capture(
    _ request: ImageCaptureRequest, scope: PresentationScope, nativeEpoch: UInt64?,
    track: PlaybackTrackID?, selection: UInt64
  ) async throws -> (ImageCaptureCandidate, UInt64) {
    let token = revision
    guard active, rendererRecovery == nil else {
      throw ImageCaptureFailure.unavailable(.outputUnavailable)
    }
    let observed = await output.observePresentation(output: .pictureInPicture)
    guard token == revision, active else { throw ImageCaptureFailure.stale }
    guard !observed.failed else { throw ImageCaptureFailure.unavailable(.outputUnavailable) }
    func current(_ frame: Frame) -> Bool {
      let identity = frame.video.identity
      return identity.scope == scope && identity.nativeEpoch == nativeEpoch
        && identity.trackID == track && frame.selection == selection
    }
    if let frozen, let frozenStamp, frozen.video.identity.scope.sourceID == scope.sourceID,
      track == nil || frozen.video.identity.trackID == track, frozen.selection == selection,
      observed.surfaceID == nil || observed.surfaceID == frozen.surface
    {
      return (
        captureCandidate(
          frozen, stamp: frozenStamp, evidence: .frozen,
          includeCaptions: request.includeCaptions), token
      )
    }
    let frames = history.filter(current)
    if let surface = observed.surfaceID {
      let matching = frames.filter { $0.surface == surface }
      if matching.count == 1, let frame = matching.first {
        return (
          captureCandidate(
            frame, stamp: observed.stamp, evidence: .renderer,
            includeCaptions: request.includeCaptions), token
        )
      }
    }
    if request.framePolicy == .currentPlaybackFrame {
      let matching = frames.filter {
        let identity = $0.video.identity
        return DisplayObservation.covers(
          observed.clock, pts: identity.pts.cmTime,
          duration: identity.duration.cmTime)
      }
      guard matching.count <= 1 else { throw ImageCaptureFailure.unavailable(.ambiguousSample) }
      if let frame = matching.first {
        let clock = PlaybackTime(observed.clock, epoch: scope.epoch)
        return (
          captureCandidate(
            frame, stamp: observed.stamp, evidence: .playbackClock(clock),
            includeCaptions: request.includeCaptions), token
        )
      }
    }
    if observed.surfaceID != nil { throw ImageCaptureFailure.unavailable(.ambiguousSample) }
    throw ImageCaptureFailure.unavailable(
      observed.rate == 0 ? .noDisplayedVideo : .runningObservationUnavailable)
  }

  private func captureCandidate(
    _ frame: Frame, stamp: VideoObservationStamp,
    evidence: ImageCaptureFrameEvidence, includeCaptions: Bool
  ) -> ImageCaptureCandidate {
    let source = frame.source
    var candidate = ImageCaptureCandidate(
      video: ObservedVideo(
        pixelBuffer: source.pixelBuffer,
        sample: source.sample, identity: frame.video.identity, output: .pictureInPicture,
        stamp: stamp, evidence: evidence))
    if includeCaptions {
      if frame.captionsEnabled {
        // Use the selection that produced this frame, even if settings have since changed.
        let withoutComponents = Set(
          frame.results.compactMap { result in
            result.key.component == nil && result.state == .unobserved ? result.key.plane : nil
          })
        candidate.useCaption(
          frame.video.captions, stamp: stamp, withoutComponents: withoutComponents)
      } else {
        candidate.captionStatus = .absent
      }
    }
    return candidate
  }
  func captionReceipt(scope: CaptionScope) async -> (caption: AppliedCaptionSnapshot?, frozen: Bool)
  {
    if !active, seedStationary, let seedCaption {
      return (seedCaption.scoped(scope, sequence: seedCaption.sequence), true)
    }
    if let frozenCaption {
      return (frozenCaption.scoped(scope, sequence: frozenCaption.sequence), frozen != nil)
    }
    await pump()
    return (nil, frozen != nil)
  }
  var usage: Usage {
    Usage(
      running: running.count, pending: pending == nil ? 0 : 1,
      retained: history.count + (seed == nil ? 0 : 1),
      yuvBytes: budget.usage.bytes, peakYUVBytes: budget.usage.peakBytes,
      gpuBytes: compositor?.gpuUsage.bytes ?? 0,
      peakGPUBytes: compositor?.gpuUsage.peakBytes ?? 0, dropped: dropped)
  }
}

private struct PiPCaptionRasterFailure: Error {
  let failure: CaptionFailure
}
