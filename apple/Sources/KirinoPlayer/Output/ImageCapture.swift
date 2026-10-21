// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

enum ImageCapture {
  static func copy(
    _ observed: ObservedVideo, captions: AppliedCaptionSnapshot?,
    captionObservation: VideoObservationStamp? = nil, budget: PresentationBudget
  ) throws -> DisplayImageSource {
    let estimate = CVPixelBufferGetDataSize(observed.pixelBuffer)
    let lease = try budget.reserve(bytes: estimate)
    var copied: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    let status = kirino_apple_copy_video_sample(observed.sample, estimate, &copied, &bytes)
    guard status == KIRINO_OK, let sample = copied?.takeRetainedValue(),
      let pixel = CMSampleBufferGetImageBuffer(sample)
    else {
      throw status == KIRINO_LIMIT
        ? ImageCaptureFailure.limit
        : ImageCaptureFailure.unsupportedPixelFormat
    }
    try lease.adjust(to: bytes)
    CVBufferSetAttachment(pixel, PresentationLease.attachmentKey, lease, .shouldNotPropagate)
    return DisplayImageSource(
      sample: sample, pixelBuffer: pixel, observed: observed,
      captions: captions, captionObservation: captionObservation, lease: lease)
  }

  static func acquire(
    includeCaptions: Bool, mailbox: CaptionPresentationMailbox, budget: PresentationBudget,
    isCurrent: @Sendable () async -> Bool = { true },
    observe: @Sendable () async throws -> ObservedVideo
  ) async throws -> DisplayImageSource {
    for _ in 0..<2 {
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      let before = includeCaptions ? mailbox.captureSnapshot() : nil
      if before?.isApplying == true {
        await Task.yield()
        continue
      }
      if includeCaptions && before?.receipt == nil {
        throw ImageCaptureFailure.unavailable(.captionUnobserved)
      }
      let video = try await observe()
      guard await isCurrent() else { throw ImageCaptureFailure.stale }
      if let before, !mailbox.captureSnapshot().matches(before) { continue }
      if let receipt = before?.receipt {
        if let scope = receipt.identity?.scope {
          guard scope == video.identity.scope else { throw ImageCaptureFailure.stale }
        } else if receipt.scope.generation != video.identity.scope.generation {
          throw ImageCaptureFailure.unavailable(.captionUnobserved)
        }
      }
      let source = try await Task.detached {
        try copy(
          video, captions: before?.receipt?.identifying(video.identity),
          captionObservation: before?.stamp, budget: budget)
      }.value
      if Task.isCancelled { throw ImageCaptureFailure.cancelled }
      guard await isCurrent() else { throw ImageCaptureFailure.stale }
      if let before, !mailbox.captureSnapshot().matches(before) { continue }
      return source
    }
    throw ImageCaptureFailure.unavailable(.captionApplying)
  }
}
