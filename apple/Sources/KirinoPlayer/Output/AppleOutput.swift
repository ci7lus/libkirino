// SPDX-License-Identifier: MPL-2.0
import CoreMedia

@OutputActor final class AppleOutput: OutputClock {
  let backend: any OutputBackend
  let events: AsyncStream<OutputEvent>
  private let continuation: AsyncStream<OutputEvent>.Continuation
  private(set) var audioEpoch: UInt64 = 0
  private(set) var videoEpoch: UInt64 = 0
  private var blocked = false
  private var failed = false
  private var revision: UInt64 = 0
  private var audioSelectionRevision: UInt64 = 0
  private var physicalFlush: Task<Bool, Never>?
  var currentTime: CMTime { backend.currentTime }
  func observePresentation() -> OutputPresentation { backend.observePresentation() }

  init(backend: any OutputBackend) {
    self.backend = backend
    let stream = AsyncStream.makeStream(of: OutputEvent.self, bufferingPolicy: .bufferingNewest(32))
    events = stream.stream
    continuation = stream.continuation
    backend.onEvent = { [weak self] event in self?.receive(event) }
  }
  deinit { continuation.finish() }

  func setRate(_ rate: Double, at time: CMTime) {
    precondition(rate.isFinite && rate >= 0 && rate <= 2)
    guard !failed, rate == 0 || !blocked else { return }
    backend.setRate(rate, at: time)
  }
  @discardableResult func flush(at time: CMTime, epoch: UInt64) async -> Bool {
    precondition(time.isNumeric)
    revision &+= 1
    let request = revision
    blocked = true
    backend.setRate(0, at: .invalid)
    if let previous = physicalFlush { _ = await previous.value }
    guard request == revision else { return false }
    let task = Task { @OutputActor [backend] in await backend.flush(at: time) }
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
    failed = false
    blocked = false
    return true
  }
  func enqueueVideo(_ sample: CMSampleBuffer, epoch: UInt64) -> EnqueueResult {
    guard !failed else { return .failed }
    guard !blocked else { return .backpressure }
    guard epoch == videoEpoch else { return .stale }
    return backend.enqueueVideo(sample)
  }
  func enqueueAudio(_ sample: CMSampleBuffer, epoch: UInt64, revision: UInt64 = 0) -> EnqueueResult
  {
    guard !failed else { return .failed }
    guard !blocked else { return .backpressure }
    guard epoch == audioEpoch else { return .stale }
    guard revision == audioSelectionRevision else { return .stale }
    return backend.enqueueAudio(sample)
  }
  func flushAudio(revision: UInt64) {
    audioSelectionRevision = revision
    backend.flushAudio()
  }
  func setVolume(_ volume: Float, muted: Bool) {
    precondition(volume.isFinite && (0...1).contains(volume))
    backend.setVolume(volume, muted: muted)
  }
  private func receive(_ event: OutputEvent) {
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
