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
/// `source` keeps HLG video as an HLG image; `sdr` maps it to sRGB with the
/// fixed curve. Other video is sRGB either way.
public enum ImageDynamicRange: Sendable, Equatable {
  case source, sdr
}
public enum ImageOutputColor: Sendable, Equatable {
  case sRGB, sRGBMappedFromHLG, hlg
}
public struct ImageCaptureRequest: Sendable {
  public let output: CaptionOutputID
  public let includeCaptions: Bool
  public let dynamicRange: ImageDynamicRange
  /// Encodes an sRGB result.
  public let encoding: ImageEncoding?
  /// Encodes an HLG result. Without it, an HLG result uses `encoding` when that is
  /// HEIF and is `invalidRequest` when that is PNG or JPEG.
  public let hlgEncoding: HLGImageEncoding?
  public init(
    output: CaptionOutputID = .normal, includeCaptions: Bool = true,
    dynamicRange: ImageDynamicRange = .source, encoding: ImageEncoding? = nil,
    hlgEncoding: HLGImageEncoding? = nil
  ) {
    self.output = output
    self.includeCaptions = includeCaptions
    self.dynamicRange = dynamicRange
    self.encoding = encoding
    self.hlgEncoding = hlgEncoding
  }
  func validate() throws {
    var qualities: [Double] = []
    switch encoding {
    case .jpeg(let quality), .heif(let quality): qualities.append(quality)
    case .png, nil: break
    }
    if case .heif(let quality) = hlgEncoding { qualities.append(quality) }
    for quality in qualities where !quality.isFinite || !(0...1).contains(quality) {
      throw ImageCaptureFailure.invalidRequest
    }
  }
  func encoding(for color: ImageOutputColor) throws -> ImageEncoding? {
    guard color == .hlg else { return encoding }
    if case .heif(let quality) = hlgEncoding { return .heif(quality: quality) }
    switch encoding {
    case .png, .jpeg: throw ImageCaptureFailure.invalidRequest
    case .heif, nil: return encoding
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
