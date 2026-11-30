// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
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
enum VideoRendererState: Equatable, Sendable {
  case available, requiresFlush
  case failed(code: Int, platformError: PlaybackPlatformError?)
}
struct PictureInPictureRendererScope: Equatable, Sendable {
  let binding: UUID
  let attachment: UUID
  let revision: UInt64
  let epoch: UInt64
  let selection: UInt64
  let videoFlush: UInt64
  let activity: UInt64
}
struct PictureInPictureSeedResetStamp: Equatable, Sendable {
  let revision: UInt64
  let videoFlush: UInt64
  let pipFlush: UInt64
  let attachment: UUID?
}
@OutputActor protocol OutputBackend: AnyObject {
  #if DEBUG
    func diagnosticSnapshot() -> OutputDiagnosticSnapshot
  #endif
  var normalVideoState: VideoRendererState { get }
  /// Whether the normal renderer accepts another sample now.
  var normalVideoReady: Bool { get }
  var pictureInPictureVideoState: VideoRendererState? { get }
  var currentTime: CMTime { get }
  var clockIsRunning: Bool { get }
  var onEvent: (@OutputActor (OutputEvent) -> Void)? { get set }
  func setRate(_ rate: Double, at: CMTime)
  func enqueueVideo(_ sample: CMSampleBuffer, output: CaptionOutputID) -> EnqueueResult
  func enqueueAudio(_ sample: CMSampleBuffer) -> EnqueueResult
  func setAudioSpatializationPolicy(_ policy: AudioSpatializationPolicy)
  func setVolume(_ volume: Float, muted: Bool)
  func flush(at: CMTime, preservingDisplayedImage: Bool) async -> Bool
  func flushVideo(output: CaptionOutputID, preservingDisplayedImage: Bool) async -> Bool
  func attachPictureInPicture(_ handle: VideoRendererHandle?) async -> Bool
  func flushAudio()
  func replaceDisplayed(with sample: CMSampleBuffer) async -> DisplayReplacementResult
  func observePresentation(output: CaptionOutputID) -> OutputPresentation
  /// May return the displayed frame of an observation at most `limit` old. The
  /// clock, rate and failure state are always current.
  func observePresentation(output: CaptionOutputID, reusingDisplayedFor limit: Duration)
    -> OutputPresentation
}
enum DisplayReplacementResult {
  case displayed
  case retained(surfaceID: UInt32)
  case failed
}
struct OutputPresentation: @unchecked Sendable {
  let clock: CMTime
  let pixelBuffer: CVPixelBuffer?
  let rate: Float
  let failed: Bool
  let stamp: VideoObservationStamp
  var videoWasDisplayed: Bool { pixelBuffer != nil }
  /// The displayed sample's surface; for a buffer mapped for an SDR screen, the
  /// surface of the sample it was mapped from.
  var surfaceID: UInt32? {
    pixelBuffer.flatMap { CVPixelBufferGetIOSurface($0)?.takeUnretainedValue() }
      .map {
        (IOSurfaceCopyValue($0, SDRDisplayConverter.sourceSurfaceKey) as? NSNumber)?
          .uint32Value ?? IOSurfaceGetID($0)
      }
  }
}

extension OutputBackend {
  #if DEBUG
    func diagnosticSnapshot() -> OutputDiagnosticSnapshot {
      .init(observedAt: diagnosticUptime())
    }
  #endif
  var normalVideoState: VideoRendererState { .available }
  var normalVideoReady: Bool { true }
  var pictureInPictureVideoState: VideoRendererState? { nil }
  func observePresentation(output: CaptionOutputID, reusingDisplayedFor limit: Duration)
    -> OutputPresentation
  { observePresentation(output: output) }
}
