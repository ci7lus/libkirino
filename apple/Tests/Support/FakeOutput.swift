// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import IOSurface

@testable import KirinoPlayer

@OutputActor final class FakeOutput: OutputBackend {
  #if DEBUG
    var diagnosticObservedAt: UInt64?
    func diagnosticSnapshot() -> OutputDiagnosticSnapshot {
      var value = OutputDiagnosticSnapshot(observedAt: diagnosticObservedAt ?? diagnosticUptime())
      value.ready = videoResult == .accepted
      value.status = videoResult == .failed ? "failed" : "available"
      value.requiresFlush = normalVideoState == .requiresFlush
      value.flushing = isFlushing
      value.clockSeconds = diagnosticSeconds(currentTime)
      value.rate = rate
      return value
    }
  #endif
  private var time = CMTime.zero
  var onCurrentTime: (@OutputActor () -> Void)?
  var currentTime: CMTime {
    get {
      onCurrentTime?()
      return time
    }
    set { time = newValue }
  }
  var rate: Double = 0
  var clockIsRunning: Bool { rate > 0 }
  /// Advances the clock in real time at the current rate until cancelled.
  func advancingClock() -> Task<Void, Never> {
    Task { @OutputActor in
      var previous = ContinuousClock.now
      while !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(5))
        let now = ContinuousClock.now
        let elapsed = previous.duration(to: now).components
        previous = now
        if rate > 0 {
          let seconds = Double(elapsed.seconds) + Double(elapsed.attoseconds) / 1e18
          currentTime = CMTimeAdd(
            currentTime, CMTime(seconds: seconds * rate, preferredTimescale: 90000))
        }
      }
    }
  }
  /// Shows the latest enqueued normal video sample whose presentation time
  /// the clock has reached, as a renderer does, until cancelled. A flush
  /// discards the samples enqueued before it.
  func displayingAtClock() -> Task<Void, Never> {
    var queued: [(sample: CMSampleBuffer, flush: Int)] = []
    let previous = onVideoSample
    onVideoSample = { [unowned self] sample in
      previous?(sample)
      queued.append((sample, physicalFlushCount))
    }
    return Task { @OutputActor in
      while !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(5))
        let now = time
        queued.removeAll { $0.flush != physicalFlushCount }
        while let first = queued.first,
          CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(first.sample), now) <= 0
        {
          displayedSample = first.sample
          queued.removeFirst()
        }
      }
    }
  }
  var onRate: (@OutputActor (Double) -> Void)?
  var onVideoSample: (@OutputActor (CMSampleBuffer) -> Void)?
  var onAudioSample: (@OutputActor (CMSampleBuffer) -> Void)?
  var onAudioAccepted: (@Sendable () -> Void)?
  private(set) var savedVolume: Float = 1
  private(set) var muted = false
  var outputVolume: Float { muted ? 0 : savedVolume }
  private(set) var audioFlushCount = 0
  var pipDisplayedSample: CMSampleBuffer?
  var onPiPVideoSample: (@OutputActor (CMSampleBuffer) -> Void)?
  var pipVideoResult = EnqueueResult.accepted
  /// Results for the next PiP enqueues, before `pipVideoResult` applies.
  var pipVideoResults: [EnqueueResult] = []
  var pipRequiresFlush = false
  private(set) var pipPhysicalFlushCount = 0
  var pipAutoComplete = true
  var pipFlushSucceeds = true
  private(set) var pipIsFlushing = false
  private var pipCompletion: CheckedContinuation<Bool, Never>?
  var onGlobalFlush: (@OutputActor () -> Void)?
  func completePiPFlush(_ success: Bool = true) {
    let pending = pipCompletion
    pipCompletion = nil
    pending?.resume(returning: success)
  }
  private(set) var pipVideoPTS: [CMTime] = []
  private(set) var pipVideoEnqueueAttempts = 0
  var displayedSample: CMSampleBuffer?
  var pendingVideoCount = 0
  var holdReplacement = false
  var replacementResult: DisplayReplacementResult = .displayed
  private(set) var replacing = false
  private var replacement: CheckedContinuation<Void, Never>?
  private(set) var physicalFlushCount = 0
  func completeReplacement() {
    replacement?.resume()
    replacement = nil
  }
  func replaceDisplayed(with sample: CMSampleBuffer) async -> DisplayReplacementResult {
    replacing = true
    if holdReplacement { await withCheckedContinuation { replacement = $0 } }
    if case .displayed = replacementResult { displayedSample = sample }
    pendingVideoCount = 0
    flushAudio()
    replacing = false
    return replacementResult
  }
  private(set) var displayedReuse: [Duration] = []
  func observePresentation(
    output: CaptionOutputID, reusingDisplayedFor limit: Duration
  ) -> OutputPresentation {
    if output == .normal { displayedReuse.append(limit) }
    return observePresentation(output: output)
  }
  private var observationRevision: UInt64 = 0
  private(set) var pipObservationCount = 0
  func observePresentation(output: CaptionOutputID) -> OutputPresentation {
    observationRevision &+= 1
    if output == .pictureInPicture { pipObservationCount += 1 }
    return OutputPresentation(
      clock: currentTime,
      pixelBuffer: (output == .normal ? displayedSample : pipDisplayedSample).flatMap {
        CMSampleBufferGetImageBuffer($0)
      },
      rate: Float(rate), failed: false,
      stamp: VideoObservationStamp(
        revision: observationRevision,
        uptimeNanoseconds: DispatchTime.now().uptimeNanoseconds))
  }
  func flushVideo(output: CaptionOutputID, preservingDisplayedImage: Bool = false) async -> Bool {
    if output == .pictureInPicture {
      pipPhysicalFlushCount += 1
      pipDisplayedSample = nil
      pipIsFlushing = true
      let result: Bool
      if pipAutoComplete {
        result = pipFlushSucceeds
      } else {
        result = await withCheckedContinuation { pipCompletion = $0 }
      }
      pipIsFlushing = false
      if result { pipRequiresFlush = false }
      return result
    }
    physicalFlushCount += 1
    pendingVideoCount = 0
    if !preservingDisplayedImage { displayedSample = nil }
    isFlushing = true
    let notify = started
    started = nil
    notify?(true)
    let result: Bool
    if autoComplete {
      result = flushSucceeds
    } else {
      result = await withCheckedContinuation { completion = $0 }
    }
    isFlushing = false
    if result { normalRequiresFlush = false }
    return result
  }
  func attachPictureInPicture(_ handle: VideoRendererHandle?) async -> Bool { true }
  func flushAudio() { audioFlushCount += 1 }
  var onEvent: (@OutputActor (OutputEvent) -> Void)?
  var autoComplete = false
  var flushSucceeds = true
  private var completion: CheckedContinuation<Bool, Never>?
  private var started: ((Bool) -> Void)?
  private(set) var isFlushing = false
  private(set) var videoPTS: [CMTime] = []
  private(set) var audioPTS: [CMTime] = []
  private(set) var audioAttempts = 0
  private(set) var mediaKinds: [PlaybackTrack.Kind] = []
  var audioResult = EnqueueResult.accepted
  var maximumAudioLead: CMTime?
  var pictureInPictureVideoState: VideoRendererState? {
    if pipRequiresFlush { return .requiresFlush }
    return pipVideoResult == .failed
      ? .failed(
        code: -11847,
        platformError: .nsError(domain: "AVFoundationErrorDomain", code: -11847)) : .available
  }
  func interruptPiPVideo() {
    pipRequiresFlush = true
    onEvent?(.pictureInPictureVideoRequiresFlush)
  }
  var normalRequiresFlush = false
  var normalVideoState: VideoRendererState {
    if normalRequiresFlush { return .requiresFlush }
    return videoResult == .failed
      ? .failed(
        code: -11847,
        platformError: .nsError(domain: "AVFoundationErrorDomain", code: -11847)) : .available
  }
  func interruptNormalVideo() {
    normalRequiresFlush = true
    onEvent?(.normalVideoRequiresFlush)
  }
  var videoResult = EnqueueResult.accepted
  var normalVideoReadyOverride: Bool?
  var normalVideoReady: Bool { normalVideoReadyOverride ?? true }
  private(set) var normalVideoEnqueueAttempts = 0
  func setRate(_ rate: Double, at time: CMTime) {
    self.rate = rate
    if time.isNumeric { currentTime = time }
    onRate?(rate)
  }
  func enqueueVideo(_ sample: CMSampleBuffer, output: CaptionOutputID) -> EnqueueResult {
    if output == .pictureInPicture {
      pipVideoEnqueueAttempts += 1
      if pipRequiresFlush { return .failed }
      let result = pipVideoResults.isEmpty ? pipVideoResult : pipVideoResults.removeFirst()
      if result == .accepted {
        pipVideoPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
        onPiPVideoSample?(sample)
      }
      return result
    }
    if normalRequiresFlush {
      onEvent?(.normalVideoRequiresFlush)
      return .backpressure
    }
    normalVideoEnqueueAttempts += 1
    if videoResult == .accepted {
      onVideoSample?(sample)
      pendingVideoCount += 1
      videoPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
      mediaKinds.append(.video)
    }
    return videoResult
  }
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult {
    audioAttempts += 1
    if let maximumAudioLead,
      CMTimeCompare(
        CMSampleBufferGetPresentationTimeStamp(sample),
        CMTimeAdd(currentTime, maximumAudioLead)) > 0
    {
      return .backpressure
    }
    if audioResult == .accepted {
      onAudioSample?(sample)
      audioPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
      mediaKinds.append(.audio)
      onAudioAccepted?()
    }
    return audioResult
  }
  private(set) var spatializationPolicy = AudioSpatializationPolicy.multichannel
  func setAudioSpatializationPolicy(_ policy: AudioSpatializationPolicy) {
    spatializationPolicy = policy
  }
  func setVolume(_ volume: Float, muted: Bool) {
    savedVolume = volume
    self.muted = muted
  }
  func flush(at time: CMTime, preservingDisplayedImage: Bool = false) async -> Bool {
    onGlobalFlush?()
    physicalFlushCount += 1
    if !preservingDisplayedImage { pipDisplayedSample = nil }
    pendingVideoCount = 0
    if !preservingDisplayedImage { displayedSample = nil }
    isFlushing = true
    let notify = started
    started = nil
    notify?(true)
    if autoComplete {
      isFlushing = false
      currentTime = time
      if flushSucceeds {
        normalRequiresFlush = false
        pipRequiresFlush = false
      }
      return flushSucceeds
    }
    let success = await withCheckedContinuation { completion = $0 }
    isFlushing = false
    if success {
      currentTime = time
      normalRequiresFlush = false
      pipRequiresFlush = false
    }
    return success
  }
  func completeFlush(_ success: Bool = true) {
    let pending = completion
    completion = nil
    pending?.resume(returning: success)
  }
  func waitForFlush() async -> Bool {
    if isFlushing { return true }
    return await withCheckedContinuation { continuation in
      let timer = Task { @OutputActor [weak self] in
        try? await Task.sleep(for: .seconds(1))
        guard !Task.isCancelled, let self else { return }
        let pending = self.started
        self.started = nil
        pending?(false)
      }
      started = { value in
        timer.cancel()
        continuation.resume(returning: value)
      }
    }
  }
}
