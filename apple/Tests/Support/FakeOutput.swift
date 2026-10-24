// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import IOSurface

@testable import KirinoPlayer

@OutputActor final class FakeOutput: OutputBackend {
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
  private(set) var pipVideoPTS: [CMTime] = []
  var displayedSample: CMSampleBuffer?
  var pendingVideoCount = 0
  var holdReplacement = false
  private(set) var replacing = false
  private var replacement: CheckedContinuation<Void, Never>?
  private(set) var physicalFlushCount = 0
  func completeReplacement() {
    replacement?.resume()
    replacement = nil
  }
  func replaceDisplayed(with sample: CMSampleBuffer) async -> Bool {
    replacing = true
    if holdReplacement { await withCheckedContinuation { replacement = $0 } }
    displayedSample = sample
    pendingVideoCount = 0
    flushAudio()
    replacing = false
    return true
  }
  private var observationRevision: UInt64 = 0
  func observePresentation(output: CaptionOutputID) -> OutputPresentation {
    observationRevision &+= 1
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
      pipDisplayedSample = nil
      return true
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
  private(set) var mediaKinds: [PlaybackTrack.Kind] = []
  var audioResult = EnqueueResult.accepted
  var videoResult = EnqueueResult.accepted
  func setRate(_ rate: Double, at time: CMTime) {
    self.rate = rate
    if time.isNumeric { currentTime = time }
    onRate?(rate)
  }
  func enqueueVideo(_ sample: CMSampleBuffer, output: CaptionOutputID) -> EnqueueResult {
    if output == .pictureInPicture {
      if pipVideoResult == .accepted {
        pipVideoPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
        onPiPVideoSample?(sample)
      }
      return pipVideoResult
    }
    if videoResult == .accepted {
      onVideoSample?(sample)
      pendingVideoCount += 1
      videoPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
      mediaKinds.append(.video)
    }
    return videoResult
  }
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult {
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
    physicalFlushCount += 1
    pipDisplayedSample = nil
    pendingVideoCount = 0
    if !preservingDisplayedImage { displayedSample = nil }
    isFlushing = true
    let notify = started
    started = nil
    notify?(true)
    if autoComplete {
      isFlushing = false
      currentTime = time
      return flushSucceeds
    }
    let success = await withCheckedContinuation { completion = $0 }
    isFlushing = false
    if success { currentTime = time }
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
