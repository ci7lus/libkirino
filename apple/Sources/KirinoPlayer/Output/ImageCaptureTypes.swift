// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation

public enum ImageEncoding: Sendable, Equatable {
  case png
  case jpeg(quality: Double)
}
public struct ImageCaptureRequest: Sendable {
  public let output: CaptionOutputID
  public let includeCaptions: Bool
  public let encoding: ImageEncoding?
  public init(
    output: CaptionOutputID = .normal, includeCaptions: Bool = true,
    encoding: ImageEncoding? = nil
  ) {
    self.output = output
    self.includeCaptions = includeCaptions
    self.encoding = encoding
  }
  func validate() throws {
    if case .jpeg(let quality) = encoding,
      !quality.isFinite || !(0...1).contains(quality)
    {
      throw ImageCaptureFailure.invalidRequest
    }
  }
}
public struct CapturedImageMetadata: Sendable {
  public let identity: PresentationIdentity
  public let output: CaptionOutputID
  public let videoObservation: VideoObservationStamp
  public let captionObservation: VideoObservationStamp?
  public let pixelWidth: Int
  public let pixelHeight: Int
  public let sourceVideoMetadata: TrackVideoMetadata
  public let cleanAperture: CGRect
  public let outputColorSpace: String
}
public final class CapturedImage: @unchecked Sendable {
  public let image: CGImage
  public let encodedData: Data?
  public let metadata: CapturedImageMetadata
  public let captions: AppliedCaptionSnapshot?
  init(
    image: CGImage, encodedData: Data?, metadata: CapturedImageMetadata,
    captions: AppliedCaptionSnapshot?
  ) {
    self.image = image
    self.encodedData = encodedData
    self.metadata = metadata
    self.captions = captions
  }
}
public struct PresentationResourceUsage: Sendable {
  public let imageJobs, imageOwners, imageBytes, peakImageBytes: Int
  public let pipPending, pipInFlight, pipBytes, peakPiPBytes, pipGPUBytes, peakPiPGPUBytes: Int
  public let pipDroppedFrames: UInt64
}

public enum ImageCaptureUnavailable: Sendable, Equatable {
  case noDisplayedVideo, runningObservationUnavailable, ambiguousSample
  case captionApplying, captionUnobserved, outputUnavailable
}

public enum ImageCaptureFailure: Error, Sendable, Equatable {
  case unavailable(ImageCaptureUnavailable)
  case busy, limit, stale, cancelled, unsupportedPixelFormat, unsupportedColorMetadata
  case invalidRequest, encodingFailed
}

final class DisplayImageSource: @unchecked Sendable {
  let sample: CMSampleBuffer
  let pixelBuffer: CVPixelBuffer
  let identity: PresentationIdentity
  let output: CaptionOutputID
  let videoObservation: VideoObservationStamp
  let captions: AppliedCaptionSnapshot?
  let captionObservation: VideoObservationStamp?
  let lease: PresentationLease
  let captionsAreBurned: Bool
  init(
    sample: CMSampleBuffer, pixelBuffer: CVPixelBuffer, observed: ObservedVideo,
    captions: AppliedCaptionSnapshot?, captionObservation: VideoObservationStamp?,
    lease: PresentationLease, captionsAreBurned: Bool = false
  ) {
    self.captionsAreBurned = captionsAreBurned
    self.sample = sample
    self.pixelBuffer = pixelBuffer
    identity = observed.identity
    output = observed.output
    videoObservation = observed.stamp
    self.captions = captions
    self.captionObservation = captionObservation
    self.lease = lease
  }
}
