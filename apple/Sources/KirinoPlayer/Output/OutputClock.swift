// SPDX-License-Identifier: MPL-2.0
import CoreMedia

@MainActor protocol OutputClock: AnyObject {
  var currentTime: CMTime { get }
  func setRate(_ rate: Double, at: CMTime)
  @discardableResult func flush(at: CMTime, epoch: UInt64) async -> Bool
}
@MainActor protocol OutputBackend: AnyObject {
  var currentTime: CMTime { get }
  var onEvent: (@MainActor (OutputEvent) -> Void)? { get set }
  func setRate(_ rate: Double, at: CMTime)
  func enqueueVideo(_ sample: CMSampleBuffer) -> EnqueueResult
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult
  func setVolume(_ volume: Float, muted: Bool)
  func flush(at: CMTime) async -> Bool
  func flushAudio()
  func observePresentation() -> OutputPresentation
}
struct OutputPresentation: Sendable {
  let clock: CMTime
  let videoWasDisplayed: Bool
  let surfaceID: UInt32?
}
extension OutputBackend {
  func observePresentation() -> OutputPresentation {
    OutputPresentation(clock: currentTime, videoWasDisplayed: false, surfaceID: nil)
  }
}
