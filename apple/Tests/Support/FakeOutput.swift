// SPDX-License-Identifier: MPL-2.0
import CoreMedia

@testable import KirinoPlayer

@OutputActor final class FakeOutput: OutputBackend {
  var currentTime = CMTime.zero
  var rate: Double = 0
  var onRate: (@OutputActor (Double) -> Void)?
  var onAudioAccepted: (@Sendable () -> Void)?
  private(set) var savedVolume: Float = 1
  private(set) var muted = false
  var outputVolume: Float { muted ? 0 : savedVolume }
  private(set) var audioFlushCount = 0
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
  func enqueueVideo(_ sample: CMSampleBuffer) -> EnqueueResult {
    if videoResult == .accepted {
      videoPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
      mediaKinds.append(.video)
    }
    return videoResult
  }
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult {
    if audioResult == .accepted {
      audioPTS.append(CMSampleBufferGetPresentationTimeStamp(sample))
      mediaKinds.append(.audio)
      onAudioAccepted?()
    }
    return audioResult
  }
  func setVolume(_ volume: Float, muted: Bool) {
    savedVolume = volume
    self.muted = muted
  }
  func flush(at time: CMTime) async -> Bool {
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
