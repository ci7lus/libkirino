// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

#if os(macOS)
  import CoreAudio
#endif

// Notification registration is confined to the output actor; Foundation permits
// removal on the thread performing final release.
private final class NotificationTokens: @unchecked Sendable {
  var values: [NSObjectProtocol] = []
  func removeAll() {
    for token in values { NotificationCenter.default.removeObserver(token) }
    values.removeAll()
  }
  deinit { removeAll() }
}

@OutputActor private final class FlushCompletion {
  private var continuation: CheckedContinuation<Bool, Never>?
  private var timeout: Task<Void, Never>?
  func wait(_ start: (@escaping @Sendable (Bool) -> Void) -> Void) async -> Bool {
    await withCheckedContinuation { continuation in
      self.continuation = continuation
      timeout = Task { @OutputActor [weak self] in
        try? await Task.sleep(for: .seconds(5))
        guard !Task.isCancelled else { return }
        self?.finish(false)
      }
      start { [weak self] success in Task { @OutputActor in self?.finish(success) } }
    }
  }
  private func finish(_ success: Bool) {
    guard let pending = continuation else { return }
    continuation = nil
    timeout?.cancel()
    timeout = nil
    pending.resume(returning: success)
  }
}

// The SDK renderer has no Sendable conformance. This handle transfers it from
// MainActor creation to OutputActor ownership, where renderer operations run.
struct VideoRendererHandle: @unchecked Sendable {
  private let value: AVSampleBufferVideoRenderer
  init(_ renderer: AVSampleBufferVideoRenderer) { value = renderer }
  @OutputActor var renderer: AVSampleBufferVideoRenderer { value }
}

// The immutable handle lets CALayer callbacks update inherited layer geometry.
// AVSampleBufferDisplayLayer operations remain confined to MainActor.
private struct PresentationCover: @unchecked Sendable {
  let layer = AVSampleBufferDisplayLayer()
}

@MainActor private final class PresentationLayer: AVSampleBufferDisplayLayer {
  private nonisolated let coverOwner = PresentationCover()
  var cover: AVSampleBufferDisplayLayer { coverOwner.layer }
  override init() { super.init() }
  func installCover() {
    cover.isHidden = true
    addSublayer(cover)
  }
  override init(layer: Any) { super.init(layer: layer) }
  required init?(coder: NSCoder) { super.init(coder: coder) }
  override func layoutSublayers() {
    super.layoutSublayers()
    coverOwner.layer.frame = bounds
  }
}

@MainActor final class VideoSurface {
  private let presentationLayer = PresentationLayer()
  var layer: AVSampleBufferDisplayLayer { presentationLayer }
  nonisolated let renderer: VideoRendererHandle
  private var heldSurface: UInt32?
  init() {
    presentationLayer.installCover()
    renderer = VideoRendererHandle(presentationLayer.sampleBufferRenderer)
  }
  func setGeometry(mode: CaptionFit) {
    let gravity: AVLayerVideoGravity = mode == .fill ? .resizeAspectFill : .resizeAspect
    if presentationLayer.videoGravity != gravity { presentationLayer.videoGravity = gravity }
    if presentationLayer.cover.videoGravity != gravity {
      presentationLayer.cover.videoGravity = gravity
    }
  }
  func hold(_ frame: FrozenCoverFrame) {
    let cover = presentationLayer.cover
    cover.frame = layer.bounds
    cover.sampleBufferRenderer.flush(removingDisplayedImage: true)
    cover.sampleBufferRenderer.enqueue(frame.sample)
    heldSurface = CMSampleBufferGetImageBuffer(frame.sample)
      .flatMap { CVPixelBufferGetIOSurface($0)?.takeUnretainedValue() }.map {
        IOSurfaceGetID($0)
      }
    cover.isHidden = false
  }
  var coverIsReady: Bool {
    let pixel = presentationLayer.cover.sampleBufferRenderer.displayedPixelBuffer()
    let surface = pixel.flatMap { CVPixelBufferGetIOSurface($0)?.takeUnretainedValue() }.map {
      IOSurfaceGetID($0)
    }
    return heldSurface != nil && heldSurface == surface
  }
  func releaseCover() {
    presentationLayer.cover.isHidden = true
    presentationLayer.cover.sampleBufferRenderer.flush(removingDisplayedImage: true)
    heldSurface = nil
  }
}

/// Copying the displayed pixel buffer is a round trip to the video queue service, so
/// a steady pump may reuse a recent copy from the same renderer.
struct DisplayedFrameReuse {
  private var entry:
    (renderer: ObjectIdentifier, buffer: CVPixelBuffer?, stamp: VideoObservationStamp)?
  func reusable(for renderer: ObjectIdentifier, within limit: Duration, now: UInt64)
    -> (buffer: CVPixelBuffer?, stamp: VideoObservationStamp)?
  {
    guard limit > .zero, let entry, entry.renderer == renderer,
      now >= entry.stamp.uptimeNanoseconds,
      Duration.nanoseconds(Int64(clamping: now - entry.stamp.uptimeNanoseconds)) <= limit
    else { return nil }
    return (entry.buffer, entry.stamp)
  }
  mutating func record(
    _ renderer: ObjectIdentifier, buffer: CVPixelBuffer?, stamp: VideoObservationStamp
  ) {
    entry = (renderer, buffer, stamp)
  }
  mutating func invalidate() { entry = nil }
}

@OutputActor final class AppleRendererBackend: OutputBackend {
  let audio = AVSampleBufferAudioRenderer()
  let synchronizer: AVSampleBufferRenderSynchronizer
  let video: AVSampleBufferVideoRenderer
  private var pip: AVSampleBufferVideoRenderer?
  var onEvent: (@OutputActor (OutputEvent) -> Void)?
  var currentTime: CMTime { synchronizer.currentTime() }
  var clockIsRunning: Bool { CMTimebaseGetRate(synchronizer.timebase) > 0 }
  private let notifications = NotificationTokens()
  private var audioObservation: NSKeyValueObservation?
  private var videoObservation: NSKeyValueObservation?
  private var pipObservation: NSKeyValueObservation?
  private let pipNotifications = NotificationTokens()
  private var running = false
  private var requestedMute = false
  @OutputActor private final class AudioFormatTransition {
    let description: CMFormatDescription
    var result: Bool?
    init(_ description: CMFormatDescription) { self.description = description }
  }
  private var acceptedAudioFormat: CMFormatDescription?
  private var audioFormatTransition: AudioFormatTransition?
  private let flushAudioFromSourceTime:
    (@OutputActor (CMTime, @escaping @Sendable (Bool) -> Void) -> Void)?

  init(
    video handle: VideoRendererHandle,
    synchronizer: AVSampleBufferRenderSynchronizer = AVSampleBufferRenderSynchronizer(),
    flushAudioFromSourceTime: (@OutputActor (CMTime, @escaping @Sendable (Bool) -> Void) -> Void)? =
      nil
  ) {
    self.synchronizer = synchronizer
    self.flushAudioFromSourceTime = flushAudioFromSourceTime
    self.video = handle.renderer
    synchronizer.addRenderer(audio)
    synchronizer.addRenderer(video)
    synchronizer.delaysRateChangeUntilHasSufficientMediaData = false
    setAudioSpatializationPolicy(.multichannel)
    audio.audioTimePitchAlgorithm = .varispeed
    audio.isMuted = true
    let center = NotificationCenter.default
    notifications.values.append(
      center.addObserver(
        forName: NSNotification.Name.AVSampleBufferAudioRendererWasFlushedAutomatically,
        object: audio, queue: nil
      ) { [weak self] notification in
        let time =
          (notification.userInfo?[AVSampleBufferAudioRendererFlushTimeKey] as? NSValue)?
          .timeValue
        Task { @OutputActor in self?.onEvent?(.automaticFlush(at: time)) }
      })
    notifications.values.append(
      center.addObserver(
        forName: NSNotification.Name
          .AVSampleBufferAudioRendererOutputConfigurationDidChange,
        object: audio, queue: nil
      ) { [weak self] _ in
        Task { @OutputActor in self?.onEvent?(.routeChanged) }
      })
    audioObservation = audio.observe(\.status, options: [.new]) { [weak self] renderer, _ in
      guard renderer.status == .failed else { return }
      let error = renderer.error.map { $0 as NSError }
      let platform = error.map { PlaybackPlatformError.nsError(domain: $0.domain, code: $0.code) }
      let code = error?.code ?? -1
      Task { @OutputActor in
        self?.onEvent?(
          .failed(
            code: code, origin: .outputAudio,
            platformError: platform))
      }
    }
    notifications.values.append(
      center.addObserver(
        forName: AVSampleBufferVideoRenderer.requiresFlushToResumeDecodingDidChangeNotification,
        object: video, queue: nil
      ) { [weak self] _ in
        Task { @OutputActor in self?.reportNormalVideoState() }
      })
    videoObservation = video.observe(\.status, options: [.new]) { [weak self] _, _ in
      Task { @OutputActor in self?.reportNormalVideoState() }
    }
  }
  var normalVideoState: VideoRendererState { state(of: video) }
  #if DEBUG
    func diagnosticSnapshot() -> OutputDiagnosticSnapshot {
      var value = OutputDiagnosticSnapshot(observedAt: diagnosticUptime())
      value.ready = video.isReadyForMoreMediaData
      value.status = String(video.status.rawValue)
      value.requiresFlush = video.requiresFlushToResumeDecoding
      if let error = video.error as NSError? {
        value.errorDomain = diagnosticDomain(error.domain)
        value.errorCode = error.code
      }
      value.clockSeconds = diagnosticSeconds(currentTime)
      value.rate = Double(CMTimebaseGetRate(video.timebase))
      return value
    }
  #endif
  var pictureInPictureVideoState: VideoRendererState? { pip.map { state(of: $0) } }
  private func state(of renderer: AVSampleBufferVideoRenderer) -> VideoRendererState {
    if renderer.requiresFlushToResumeDecoding { return .requiresFlush }
    guard renderer.status == .failed else { return .available }
    let error = renderer.error.map { $0 as NSError }
    return .failed(
      code: error?.code ?? -1,
      platformError: error.map { .nsError(domain: $0.domain, code: $0.code) })
  }
  private func reportPiPVideoState(rendererID: ObjectIdentifier) {
    guard let pip, ObjectIdentifier(pip) == rendererID else { return }
    if state(of: pip) == .requiresFlush { onEvent?(.pictureInPictureVideoRequiresFlush) }
  }

  private func reportNormalVideoState() {
    switch normalVideoState {
    case .available: break
    case .requiresFlush: onEvent?(.normalVideoRequiresFlush)
    case .failed(let code, let platform):
      onEvent?(.failed(code: code, origin: .outputVideo, platformError: platform))
    }
  }

  func attachPictureInPicture(_ handle: VideoRendererHandle?) async -> Bool {
    pipObservation = nil
    pipNotifications.removeAll()
    if let old = pip {
      guard await flushVideo(output: .pictureInPicture) else { return false }
      let removal = FlushCompletion()
      let removed = await removal.wait { done in
        synchronizer.removeRenderer(old, at: .invalid, completionHandler: done)
      }
      guard removed else { return false }
      pip = nil
    }
    if let handle {
      let renderer = handle.renderer
      pip = renderer
      synchronizer.addRenderer(renderer)
      let rendererID = ObjectIdentifier(renderer)
      pipObservation = renderer.observe(\.status, options: [.new]) { [weak self] _, _ in
        Task { @OutputActor in self?.reportPiPVideoState(rendererID: rendererID) }
      }
      let token = NotificationCenter.default.addObserver(
        forName: AVSampleBufferVideoRenderer.requiresFlushToResumeDecodingDidChangeNotification,
        object: renderer, queue: nil
      ) { [weak self] _ in
        Task { @OutputActor in self?.reportPiPVideoState(rendererID: rendererID) }
      }
      pipNotifications.values.append(token)
    }
    return true
  }
  func setRate(_ rate: Double, at time: CMTime) {
    running = rate > 0
    applyMute()
    if rate > 0 {
      let algorithm: AVAudioTimePitchAlgorithm = rate == 1 ? .varispeed : .spectral
      if audio.audioTimePitchAlgorithm != algorithm {
        audio.audioTimePitchAlgorithm = algorithm
      }
    }
    // The synchronizer's `rate` getter can briefly report the previous rate
    // after a change; its timebase reflects the applied rate immediately.
    if !time.isValid && Float(CMTimebaseGetRate(synchronizer.timebase)) == Float(rate) { return }
    synchronizer.setRate(Float(rate), time: time)
  }
  var normalVideoReady: Bool { video.isReadyForMoreMediaData }
  func enqueueVideo(_ sample: CMSampleBuffer, output: CaptionOutputID) -> EnqueueResult {
    guard let video = output == .normal ? video : pip else { return .stale }
    switch state(of: video) {
    case .available: break
    case .requiresFlush:
      if output == .normal {
        reportNormalVideoState()
      } else {
        reportPiPVideoState(rendererID: ObjectIdentifier(video))
      }
      return .backpressure
    case .failed: return .failed
    }
    guard valid(sample, mediaType: kCMMediaType_Video), video.status != .failed else {
      return .failed
    }
    guard video.isReadyForMoreMediaData else { return .backpressure }
    video.enqueue(sample)
    if state(of: video) == .requiresFlush {
      if output == .normal {
        reportNormalVideoState()
      } else {
        reportPiPVideoState(rendererID: ObjectIdentifier(video))
      }
      return .backpressure
    }
    return video.status == .failed ? .failed : .accepted
  }
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult {
    guard valid(sample, mediaType: kCMMediaType_Audio), audio.status != .failed,
      let description = CMSampleBufferGetFormatDescription(sample),
      CMSampleBufferGetPresentationTimeStamp(sample).isNumeric
    else { return .failed }
    if let transition = audioFormatTransition {
      guard transition.result != nil else { return .backpressure }
      if !CMFormatDescriptionEqual(transition.description, otherFormatDescription: description) {
        audioFormatTransition = nil
      }
    }
    if audioFormatTransition == nil, let acceptedAudioFormat,
      !CMFormatDescriptionEqual(acceptedAudioFormat, otherFormatDescription: description)
    {
      let transition = AudioFormatTransition(description)
      audioFormatTransition = transition
      let completion: @Sendable (Bool) -> Void = { [weak self] result in
        Task { @OutputActor in
          guard let self, self.audioFormatTransition === transition else { return }
          transition.result = result
        }
      }
      let time = CMSampleBufferGetPresentationTimeStamp(sample)
      if let flushAudioFromSourceTime {
        flushAudioFromSourceTime(time, completion)
      } else {
        audio.flush(fromSourceTime: time, completionHandler: completion)
      }
      return .backpressure
    }
    guard audio.isReadyForMoreMediaData else { return .backpressure }
    audio.enqueue(sample)
    guard audio.status != .failed else { return .failed }
    acceptedAudioFormat = description
    audioFormatTransition = nil
    return .accepted
  }
  func setAudioSpatializationPolicy(_ policy: AudioSpatializationPolicy) {
    audio.allowedAudioSpatializationFormats = policy == .multichannel ? .multichannel : []
  }
  func setVolume(_ volume: Float, muted: Bool) {
    audio.volume = 1
    requestedMute = muted
    applyMute()
  }
  private func applyMute() {
    let muted = requestedMute || !running
    if audio.isMuted != muted { audio.isMuted = muted }
  }
  private func audioDrainSeconds() -> Double {
    #if os(macOS)
      func property<T>(
        _ object: AudioObjectID, _ selector: AudioObjectPropertySelector,
        _ scope: AudioObjectPropertyScope, initial: T
      ) -> T? {
        var address = AudioObjectPropertyAddress(
          mSelector: selector, mScope: scope, mElement: kAudioObjectPropertyElementMain)
        var value = initial
        var size = UInt32(MemoryLayout<T>.size)
        let status = withUnsafeMutableBytes(of: &value) {
          AudioObjectGetPropertyData(object, &address, 0, nil, &size, $0.baseAddress!)
        }
        return status == noErr ? value : nil
      }
      guard
        let device = property(
          AudioObjectID(kAudioObjectSystemObject),
          kAudioHardwarePropertyDefaultOutputDevice,
          kAudioObjectPropertyScopeGlobal, initial: AudioObjectID(0)),
        let frames = property(
          device, kAudioDevicePropertyBufferFrameSize,
          kAudioObjectPropertyScopeGlobal, initial: UInt32(0)),
        let latency = property(
          device, kAudioDevicePropertyLatency,
          kAudioObjectPropertyScopeOutput, initial: UInt32(0)),
        let safety = property(
          device, kAudioDevicePropertySafetyOffset,
          kAudioObjectPropertyScopeOutput, initial: UInt32(0)),
        let rate = property(
          device, kAudioDevicePropertyNominalSampleRate,
          kAudioObjectPropertyScopeGlobal, initial: Double(0)), rate > 0
      else { return 0 }
      let seconds = (Double(frames) + Double(latency) + Double(safety)) / rate
    #else
      let session = AVAudioSession.sharedInstance()
      let seconds = session.ioBufferDuration + session.outputLatency
    #endif
    return seconds.isFinite ? min(1, max(0, seconds)) : 0
  }
  func flushVideo(output: CaptionOutputID, preservingDisplayedImage: Bool = false) async -> Bool {
    displayed[output] = nil
    guard let video = output == .normal ? video : pip else { return true }
    let gate = FlushCompletion()
    defer { displayed[output] = nil }
    return await gate.wait { done in
      video.flush(
        removingDisplayedImage: !preservingDisplayedImage, completionHandler: { done(true) })
    }
  }
  func flushAudio() {
    acceptedAudioFormat = nil
    audioFormatTransition = nil
    audio.flush()
  }
  func replaceDisplayed(with sample: CMSampleBuffer) async -> DisplayReplacementResult {
    displayed[.normal] = nil
    flushAudio()
    let gate = FlushCompletion()
    guard
      await gate.wait({ done in
        video.flush(removingDisplayedImage: false, completionHandler: { done(true) })
      })
    else {
      return .failed
    }
    displayed[.normal] = nil
    guard
      let expected = CMSampleBufferGetImageBuffer(sample).flatMap({
        CVPixelBufferGetIOSurface($0)?.takeUnretainedValue()
      })
    else {
      return .failed
    }
    video.enqueue(sample)
    let deadline = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < deadline {
      if observePresentation(output: .normal).surfaceID == IOSurfaceGetID(expected) {
        return .displayed
      }
      if video.status == .failed { return .failed }
      try? await Task.sleep(for: .milliseconds(1))
    }
    let observed = observePresentation(output: .normal)
    guard !observed.failed, let surfaceID = observed.surfaceID else { return .failed }
    return .retained(surfaceID: surfaceID)
  }
  private var observationRevision: UInt64 = 0
  private var displayed: [CaptionOutputID: DisplayedFrameReuse] = [:]
  func observePresentation(output: CaptionOutputID) -> OutputPresentation {
    observePresentation(output: output, reusingDisplayedFor: .zero)
  }
  func observePresentation(output: CaptionOutputID, reusingDisplayedFor limit: Duration)
    -> OutputPresentation
  {
    let renderer = output == .normal ? video : pip
    let observed: (buffer: CVPixelBuffer?, stamp: VideoObservationStamp)
    if let renderer,
      let reused = displayed[output]?.reusable(
        for: ObjectIdentifier(renderer), within: limit,
        now: DispatchTime.now().uptimeNanoseconds)
    {
      observed = reused
    } else {
      let buffer = renderer?.displayedPixelBuffer()
      observationRevision &+= 1
      observed = (
        buffer,
        VideoObservationStamp(
          revision: observationRevision,
          uptimeNanoseconds: DispatchTime.now().uptimeNanoseconds)
      )
      if let renderer {
        displayed[output, default: .init()].record(
          ObjectIdentifier(renderer), buffer: buffer, stamp: observed.stamp)
      } else {
        displayed[output] = nil
      }
    }
    return OutputPresentation(
      clock: currentTime, pixelBuffer: observed.buffer,
      rate: renderer.map { Float(CMTimebaseGetRate($0.timebase)) } ?? 0,
      failed: renderer?.status == .failed,
      stamp: observed.stamp)
  }
  func flush(at time: CMTime, preservingDisplayedImage: Bool = false) async -> Bool {
    displayed[.normal] = nil
    flushAudio()
    let pipFlushed =
      preservingDisplayedImage ? true : await flushVideo(output: .pictureInPicture)
    let gate = FlushCompletion()
    let flushed = await gate.wait { done in
      video.flush(
        removingDisplayedImage: !preservingDisplayedImage, completionHandler: { done(true) }
      )
    }
    displayed[.normal] = nil
    guard flushed, pipFlushed, audio.status != .failed, video.status != .failed else {
      return false
    }
    synchronizer.setRate(0, time: time)
    let deadline = ContinuousClock.now + .seconds(1)
    while ContinuousClock.now < deadline {
      let difference = CMTimeGetSeconds(CMTimeSubtract(currentTime, time))
      if difference.isFinite && abs(difference) < 0.000001
        && CMTimebaseGetRate(synchronizer.timebase) == 0
      {
        do {
          try await Task.sleep(for: .seconds(audioDrainSeconds()))
        } catch { return false }
        return true
      }
      try? await Task.sleep(for: .milliseconds(1))
    }
    return false
  }
  private func valid(_ sample: CMSampleBuffer, mediaType: CMMediaType) -> Bool {
    guard CMSampleBufferIsValid(sample),
      let description = CMSampleBufferGetFormatDescription(sample)
    else { return false }
    return CMFormatDescriptionGetMediaType(description) == mediaType
  }
}

extension AppleOutput {
  convenience init(video: VideoRendererHandle) {
    self.init(backend: AppleRendererBackend(video: video))
  }
}
