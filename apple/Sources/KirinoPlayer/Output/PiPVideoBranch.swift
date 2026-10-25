// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

actor PiPVideoBranch {
  private final class Job: @unchecked Sendable {
    var media: OwnedMedia?
    var ownedSource: DisplayImageSource?
    let identity: PresentationIdentity
    let plan: PiPCaptionPlan
    let selection: UInt64
    let stationary: Bool
    init(
      _ media: OwnedMedia, identity: PresentationIdentity, plan: PiPCaptionPlan,
      stationary: Bool = false
    ) {
      self.stationary = stationary
      selection = media.videoRevision
      self.media = media
      self.identity = identity
      self.plan = plan
    }
    init(
      source: DisplayImageSource, identity: PresentationIdentity, plan: PiPCaptionPlan,
      selection: UInt64, stationary: Bool = false
    ) {
      self.stationary = stationary
      ownedSource = source
      self.identity = identity
      self.plan = plan
      self.selection = selection
    }
    func copy(budget: PresentationBudget) throws -> DisplayImageSource {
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
      return try ImageCapture.copy(
        ObservedVideo(
          pixelBuffer: pixel, sample: media.sample,
          identity: identity, output: .pictureInPicture,
          stamp: VideoObservationStamp(revision: 0, uptimeNanoseconds: 0)),
        captions: nil, budget: budget)
    }
    deinit { media?.releasePiPStaging() }
  }
  private struct Frame: Sendable {
    let source: DisplayImageSource
    let video: CompositedVideo
    let results: [CaptionRenderResult]
    let selection: UInt64
    let stationary: Bool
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
  private var compositor: YUVCaptionCompositor?
  private var active = false
  private var revision: UInt64 = 0
  private var scope: PresentationScope?
  private var running: [UUID: Task<Void, Never>] = [:]
  private var ready: [UUID: Frame] = [:]
  private var pending: Job?
  private var history: [Frame] = []
  private var frozen: Frame?
  private var frozenCaption: AppliedCaptionSnapshot?
  private var nativeTarget: CaptionTarget?
  private var lastOffered: VideoSampleIdentity?
  private var confirmed: PresentationIdentity?
  private var dropped = 0
  private(set) var lastFailure: PictureInPictureFailure?
  private var pumping = false
  private var lastEnqueued = CMTime.invalid
  private var displayedSurface: UInt32?
  private(set) var submittedEnd = CMTime.invalid
  init(
    output: AppleOutput, captions: CaptionCoordinator,
    limits: PlaybackLimits = PlaybackLimits(),
    composer: @escaping @Sendable (PresentationBudget) async throws -> YUVCaptionCompositor = {
      try await YUVCaptionCompositor.make(outputBudget: $0)
    }, capacity: @escaping @Sendable (Bool) async -> Void = { _ in }
  ) {
    self.limits = limits
    budget = PresentationBudget(maxOwners: 32, maxBytes: limits.maxPiPYUVBytes)
    self.output = output
    self.captions = captions
    self.composer = composer
    self.capacity = capacity
  }
  func setEnabled(_ enabled: Bool) async {
    active = enabled
    if !enabled { await clear() }
    await capacity(enabled)
  }
  func invalidate(beforeGeneration: UInt64, preservingDisplayed: Bool = false) async {
    guard scope == nil || scope!.generation < beforeGeneration else { return }
    if preservingDisplayed, frozen == nil { await freeze() }
    await clear(preservingFrozen: preservingDisplayed)
  }
  var hasFrozen: Bool { frozen != nil }
  func reset() async { await clear() }
  func freeze() async {
    guard let (frame, _) = await observedFrame() else { return }
    frozen = frame
    frozenCaption = await confirm(frame)
  }
  func configurationChanged() async {
    await clear()
    _ = await output.flushPictureInPicture()
    await capacity(active)
  }
  private func clear(preservingFrozen: Bool = false) async {
    revision &+= 1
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
    }
    lastFailure = nil
    await capacity(active && running.count < limits.maxPiPInFlight)
  }
  func offer(
    _ media: OwnedMedia, scope: PresentationScope, captionScope: CaptionScope,
    timeline: CaptionTimeline?, catalog: PlaybackCatalog, stationary: Bool = false
  ) async {
    guard active, media.kind == .video, let sampleID = media.sampleID,
      media.workerGeneration == scope.generation, media.trackID.sourceID == scope.sourceID,
      let pixel = CMSampleBufferGetImageBuffer(media.sample)
    else {
      media.releasePiPStaging()
      return
    }
    if self.scope != scope {
      await clear()
      self.scope = scope
    }
    guard sampleID != lastOffered else {
      media.releasePiPStaging()
      return
    }
    lastOffered = sampleID
    let identity = PresentationIdentity(
      scope: scope, nativeEpoch: media.nativeEpoch,
      sampleID: sampleID, trackID: media.trackID,
      pts: PlaybackTime(
        CMSampleBufferGetPresentationTimeStamp(media.sample), epoch: scope.epoch),
      duration: PlaybackTime(CMSampleBufferGetDuration(media.sample), epoch: scope.epoch))
    let target: CaptionTarget
    do {
      target = try Self.captionTarget(pixel)
    } catch {
      media.releasePiPStaging()
      lastFailure = Self.failure(error)
      return
    }
    if let previous = nativeTarget, previous != target {
      await clear()
      self.scope = scope
      _ = await output.flushPictureInPicture()
    }
    nativeTarget = target
    let token = revision
    let plan = await captions.videoPlan(
      timeline: timeline, catalog: catalog, identity: identity,
      scope: captionScope, target: target)
    guard token == revision, active, self.scope == scope else {
      media.releasePiPStaging()
      return
    }
    if pending != nil { dropped += 1 }
    pending = Job(media, identity: identity, plan: plan, stationary: stationary)
    launch()
    await capacity(running.count < limits.maxPiPInFlight || pending == nil)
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
        target = try Self.captionTarget(source.pixelBuffer)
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
        stationary: stationary)
      launch()
    }
    await capacity(active && (running.count < limits.maxPiPInFlight || pending == nil))
  }
  private static func captionTarget(_ pixel: CVPixelBuffer) throws -> CaptionTarget {
    let (numerator, denominator) = try ImageVideoMetadata.pixelAspectRatio(pixel)
    // The compositor maps this square-pixel canvas back to the complete coded buffer.
    // Clean aperture cropping and the original SAR remain properties of the video sample.
    let layout = try ImageOutputLayout.make(
      width: CVPixelBufferGetWidth(pixel), height: CVPixelBufferGetHeight(pixel),
      sarNumerator: numerator, sarDenominator: denominator)
    let target = CaptionTarget(
      pixelWidth: Int32(layout.width), pixelHeight: Int32(layout.height))
    guard target.isValid else { throw YUVCompositionFailure.resourceLimit }
    return target
  }
  private func launch() {
    while active, running.count < limits.maxPiPInFlight, let job = pending {
      pending = nil
      let id = UUID()
      let token = revision
      running[id] = Task { [self, job, budget, captions, composer] in
        do {
          let source = try await Task.detached { try job.copy(budget: budget) }.value
          try Task.checkCancellation()
          let compositor: YUVCaptionCompositor
          if let current = self.compositor {
            compositor = current
          } else {
            let made = try await composer(budget)
            compositor = self.compositor ?? made
            self.compositor = compositor
          }
          let results = await captions.renderVideoPlan(job.plan)
          guard await captions.videoResultsAreCurrent(results) else {
            throw PlaybackFailure.cancelled
          }
          if let failure = results.compactMap({ $0.failure }).first {
            throw PiPCaptionRasterFailure(failure: failure)
          }
          let receipt = AppliedCaptionSnapshot(
            scope: job.plan.results[0].key.scope,
            sequence: 0, results: results, position: job.identity.pts,
            output: .pictureInPicture, identity: job.identity)
          let video = try await compositor.compose(
            sample: source.sample,
            identity: job.identity, captions: receipt)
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
              source: source, video: video, results: results,
              selection: job.selection, stationary: job.stationary
            ))
        } catch {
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
    guard active, !pumping else { return }
    pumping = true
    defer { pumping = false }
    if let (frame, _) = await observedFrame() {
      displayedSurface = frame.surface
      let receipt = await confirm(frame)
      if frozen?.video.identity == frame.video.identity { frozenCaption = receipt }
      let pts = frame.video.identity.pts.cmTime
      history.removeAll { CMTimeCompare($0.video.identity.pts.cmTime, pts) < 0 }
    }
    let token = revision
    let sorted = ready.sorted {
      CMTimeCompare($0.value.video.identity.pts.cmTime, $1.value.video.identity.pts.cmTime)
        < 0
    }
    for (id, frame) in sorted {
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
        finish(id, dropped: true)
        continue
      }
      if await output.videoEpoch < frame.video.identity.scope.epoch { continue }
      let result = await output.enqueueVideo(
        frame.video.sample, output: .pictureInPicture,
        epoch: frame.video.identity.scope.epoch, revision: frame.selection)
      guard token == revision else { return }
      switch result {
      case .accepted:
        lastEnqueued = frame.video.identity.pts.cmTime
        submittedEnd = end
        history.append(frame)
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
      case .backpressure: break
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
    return (matches[0], observed)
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
  func captionReceipt(scope: CaptionScope) async -> (caption: AppliedCaptionSnapshot?, frozen: Bool)
  {
    if let frozenCaption {
      return (frozenCaption.scoped(scope, sequence: frozenCaption.sequence), frozen != nil)
    }
    await pump()
    return (nil, frozen != nil)
  }
  func capture(includeCaptions: Bool, budget: PresentationBudget) async throws
    -> DisplayImageSource
  {
    for _ in 0..<2 {
      guard let (frame, observed) = await observedFrame(), let pixel = observed.pixelBuffer
      else {
        throw ImageCaptureFailure.unavailable(.noDisplayedVideo)
      }
      let token = revision
      let receipt: AppliedCaptionSnapshot?
      if frozen?.video.identity == frame.video.identity {
        receipt = frozenCaption
      } else {
        receipt = await confirm(frame)
      }
      if includeCaptions, receipt == nil {
        throw ImageCaptureFailure.unavailable(.captionUnobserved)
      }
      let captionStamp = receipt.map {
        VideoObservationStamp(
          revision: $0.sequence,
          uptimeNanoseconds: observed.stamp.uptimeNanoseconds)
      }
      let sample = includeCaptions ? frame.video.sample : frame.source.sample
      let input = ObservedVideo(
        pixelBuffer: includeCaptions ? pixel : frame.source.pixelBuffer,
        sample: sample, identity: frame.video.identity, output: .pictureInPicture,
        stamp: observed.stamp)
      let source = try await Task.detached {
        try ImageCapture.copy(
          input, captions: includeCaptions ? receipt : nil,
          captionObservation: includeCaptions ? captionStamp : nil, budget: budget,
          captionsAreBurned: includeCaptions)
      }.value
      if token == revision, let (after, _) = await observedFrame(),
        after.video.identity == frame.video.identity
      {
        return source
      }
    }
    throw ImageCaptureFailure.unavailable(.captionApplying)
  }
  var usage: Usage {
    Usage(
      running: running.count, pending: pending == nil ? 0 : 1, retained: history.count,
      yuvBytes: budget.usage.bytes, peakYUVBytes: budget.usage.peakBytes,
      gpuBytes: compositor?.gpuUsage.bytes ?? 0,
      peakGPUBytes: compositor?.gpuUsage.peakBytes ?? 0, dropped: dropped)
  }
}

private struct PiPCaptionRasterFailure: Error {
  let failure: CaptionFailure
}
