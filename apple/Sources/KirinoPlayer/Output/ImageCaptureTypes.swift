// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation

public enum ImageEncoding: Sendable, Equatable {
  case png
  case jpeg(quality: Double)
  /// Ten-bit for an HLG image, eight-bit for an sRGB image.
  case heif(quality: Double)
}
/// The only encoding that keeps an HLG image.
public enum HLGImageEncoding: Sendable, Equatable {
  case heif(quality: Double)
}
/// What a capture of HLG video returns. Video that is not HLG is always sRGB.
public enum HLGVideoImage: Sendable, Equatable {
  /// A 10-bit BT.2100 HLG image.
  case hlg(HLGImageEncoding?)
  /// An 8-bit sRGB image mapped with the fixed curve.
  case sdr(ImageEncoding?)
}
public enum ImageOutputColor: Sendable, Equatable {
  case sRGB, sRGBMappedFromHLG, hlg
}
/// The source's colour is known only after capture, so the request says what to
/// return for each kind of video.
public struct ImageCaptureRequest: Sendable {
  public let output: CaptionOutputID
  public let includeCaptions: Bool
  /// Encodes the sRGB image of video that is not HLG.
  public let sdrVideo: ImageEncoding?
  public let hlgVideo: HLGVideoImage
  public init(
    output: CaptionOutputID = .normal, includeCaptions: Bool = true,
    sdrVideo: ImageEncoding? = nil, hlgVideo: HLGVideoImage = .hlg(nil)
  ) {
    self.output = output
    self.includeCaptions = includeCaptions
    self.sdrVideo = sdrVideo
    self.hlgVideo = hlgVideo
  }
  func validate() throws {
    let hlgEncoding: ImageEncoding? =
      switch hlgVideo {
      case .hlg(.heif(let quality)?): .heif(quality: quality)
      case .hlg(nil): nil
      case .sdr(let encoding): encoding
      }
    for encoding in [sdrVideo, hlgEncoding] {
      switch encoding {
      case .jpeg(let quality), .heif(let quality):
        guard quality.isFinite, (0...1).contains(quality) else {
          throw ImageCaptureFailure.invalidRequest
        }
      case .png, nil: break
      }
    }
  }
  func plan(hlgSource: Bool) -> (ImageOutputColor, ImageEncoding?) {
    guard hlgSource else { return (.sRGB, sdrVideo) }
    switch hlgVideo {
    case .hlg(.heif(let quality)?): return (.hlg, .heif(quality: quality))
    case .hlg(nil): return (.hlg, nil)
    case .sdr(let encoding): return (.sRGBMappedFromHLG, encoding)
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
  public let outputColor: ImageOutputColor
}
public final class CapturedImage: @unchecked Sendable {
  public let image: CGImage
  public let encodedData: Data?
  /// The encoding of `encodedData`, chosen from the request for this video.
  public let encoding: ImageEncoding?
  public let metadata: CapturedImageMetadata
  public let captions: AppliedCaptionSnapshot?
  init(
    image: CGImage, encodedData: Data?, encoding: ImageEncoding?,
    metadata: CapturedImageMetadata, captions: AppliedCaptionSnapshot?
  ) {
    self.image = image
    self.encodedData = encodedData
    self.encoding = encodedData == nil ? nil : encoding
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
