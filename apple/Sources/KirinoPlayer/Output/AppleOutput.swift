// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

@OutputActor final class AppleOutput: OutputClock {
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
  private var pipBlocked = false
  private var pipFlushSerial: UInt64 = 0
  private var pipFrozen = false
  func markPictureInPictureFrozen(_ value: Bool) { pipFrozen = value }
  private var videoFlushSerial: UInt64 = 0
  private var physicalFlush: Task<Bool, Never>?
  private var frozen: FrozenVideo?
  var currentTime: CMTime { backend.currentTime }
  func observePresentation(output: CaptionOutputID) -> OutputPresentation {
    backend.observePresentation(output: output)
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
    if let previous = physicalFlush { _ = await previous.value }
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
    let status = kirino_apple_copy_video_sample(media.sample, max(0, maxBytes), &copy, &bytes)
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
    let task = Task { @OutputActor [backend] in
      await backend.replaceDisplayed(with: video.sample)
    }
    physicalFlush = task
    let replaced = await task.value
    guard replaced, request == revision else { return .unavailable(.rendererFailed) }
    physicalFlush = nil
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
    blocked = true
    backend.setRate(0, at: .invalid)
    if let previous = physicalFlush { _ = await previous.value }
    guard request == revision else { return false }
    let task = Task { @OutputActor [backend] in
      await backend.flush(
        at: time, preservingDisplayedImage: preservingFrozen && (frozen != nil || pipFrozen)
      )
    }
    physicalFlush = task
    let success = await task.value
    guard request == revision else { return false }
    physicalFlush = nil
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
    return true
  }
  func enqueueVideo(
    _ sample: CMSampleBuffer, output: CaptionOutputID, epoch: UInt64, revision: UInt64 = 0
  )
    -> EnqueueResult
  {
    guard !failed else { return .failed }
    guard !blocked, !routeBlocked else { return .backpressure }
    guard epoch == videoEpoch, revision == videoSelectionRevision else { return .stale }
    guard !videoBlocked, output != .pictureInPicture || !pipBlocked else {
      return .backpressure
    }
    return backend.enqueueVideo(sample, output: output)
  }
  private var pipAttachment: Task<Bool, Never>?
  private var pipAttachmentID: UUID?
  func attachPictureInPicture(_ handle: VideoRendererHandle?) async -> Bool {
    let earlier = pipAttachment
    let id = UUID()
    pipAttachmentID = id
    let task = Task { @OutputActor [backend] in
      if let earlier { _ = await earlier.value }
      return await backend.attachPictureInPicture(handle)
    }
    pipAttachment = task
    let result = await task.value
    if pipAttachmentID == id {
      pipAttachment = nil
      pipAttachmentID = nil
    }
    return result
  }
  func flushPictureInPicture() async -> Bool {
    pipFlushSerial &+= 1
    let serial = pipFlushSerial
    pipBlocked = true
    let success = await backend.flushVideo(
      output: .pictureInPicture, preservingDisplayedImage: false)
    guard serial == pipFlushSerial else { return false }
    pipBlocked = false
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
    videoSelectionRevision = selection
    videoBlocked = true
    if !keepingClock { backend.setRate(0, at: .invalid) }
    let earlier = physicalFlush
    let preserve = preservingFrozen && frozen != nil
    let task = Task { @OutputActor [backend] in
      if let earlier { _ = await earlier.value }
      let normal = await backend.flushVideo(output: .normal, preservingDisplayedImage: preserve)
      let pip = await backend.flushVideo(output: .pictureInPicture, preservingDisplayedImage: false)
      return normal && pip
    }
    physicalFlush = task
    let result = await task.value
    guard serial == videoFlushSerial, global == revision else { return false }
    physicalFlush = nil
    videoBlocked = false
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
    if managedAudioRoutes, event == .routeChanged {
      continuation.yield(event)
      return
    }
    revision &+= 1  // invalidate an in-flight flush before its completion can reopen supply
    switch event {
    case .automaticFlush, .routeChanged:
      blocked = true
      backend.setRate(0, at: .invalid)
    case .failed:
      failed = true
      blocked = true
      backend.setRate(0, at: .invalid)
    }
    continuation.yield(event)
  }
}
