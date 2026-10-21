// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import IOSurface

@globalActor actor OutputActor {
  static let shared = OutputActor()
  static func run<T: Sendable>(_ body: @OutputActor @Sendable () throws -> T) async rethrows -> T {
    try await body()
  }
}

@OutputActor protocol OutputClock: AnyObject {
  var currentTime: CMTime { get }
  func setRate(_ rate: Double, at: CMTime)
  @discardableResult func flush(at: CMTime, epoch: UInt64) async -> Bool
}
@OutputActor protocol OutputBackend: AnyObject {
  var currentTime: CMTime { get }
  var onEvent: (@OutputActor (OutputEvent) -> Void)? { get set }
  func setRate(_ rate: Double, at: CMTime)
  func enqueueVideo(_ sample: CMSampleBuffer) -> EnqueueResult
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult
  func setVolume(_ volume: Float, muted: Bool)
  func flush(at: CMTime, preservingDisplayedImage: Bool) async -> Bool
  func flushVideo() async -> Bool
  func flushAudio()
  func replaceDisplayed(with sample: CMSampleBuffer) async -> Bool
  func observePresentation() -> OutputPresentation
}
struct OutputPresentation: @unchecked Sendable {
  let clock: CMTime
  let pixelBuffer: CVPixelBuffer?
  let rate: Float
  let failed: Bool
  let stamp: VideoObservationStamp
  var videoWasDisplayed: Bool { pixelBuffer != nil }
  var surfaceID: UInt32? {
    pixelBuffer.flatMap { CVPixelBufferGetIOSurface($0)?.takeUnretainedValue() }
      .map { IOSurfaceGetID($0) }
  }
}
extension OutputBackend {
  func observePresentation() -> OutputPresentation {
    OutputPresentation(
      clock: currentTime, pixelBuffer: nil, rate: 0, failed: false,
      stamp: VideoObservationStamp(revision: 0, uptimeNanoseconds: 0))
  }
}
