// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation

public enum ImageEncoding: Sendable, Equatable {
  case png
  case jpeg(quality: Double)
  /// Ten-bit for an HDR image, eight-bit for an sRGB image.
  case heif(quality: Double)
}
/// The encoding that preserves HDR.
public enum HDRImageEncoding: Sendable, Equatable {
  case heif(quality: Double)
}
/// The output for an HLG or PQ video frame.
public enum HDRVideoImage: Sendable, Equatable {
  /// A 10-bit BT.2100 image with the input's transfer function.
  case preserve(HDRImageEncoding?)
  /// An 8-bit sRGB image mapped with the fixed curve.
  case sdr(ImageEncoding?)
}
public enum ImageOutputColor: Sendable, Equatable {
  case sRGB, sRGBMappedFromHLG, sRGBMappedFromPQ, hlg, pq

  var isHDR: Bool { self == .hlg || self == .pq }
}
public enum ImageCaptureFramePolicy: Sendable, Equatable {
  /// Use an observed frame, or the accepted frame covering the playback clock.
  /// Include matching captions available when the frame is selected.
  case currentPlaybackFrame
  /// Require a renderer observation or a frame held by the output.
  /// If captions are requested, require a matching caption observation.
  case displayedOnly
}

public enum ImageCaptureFrameEvidence: Sendable, Equatable {
  case renderer, frozen
  case playbackClock(PlaybackTime)
}

public enum ImageCaptureCaptionStatus: Sendable, Equatable {
  case notRequested, applied, absent
  case unavailable(ImageCaptureUnavailable)
}
/// The source's colour is known only after capture, so the request says what to
/// return for each kind of video.
public struct ImageCaptureRequest: Sendable {
  public let includeCaptions: Bool
  /// Minimum height of the exported image after cropping, in pixels (1...2160).
  /// Nil keeps the native height. Larger images are never reduced.
  public let minimumOutputHeight: Int?
  /// Encodes a captured SDR frame.
  public let sdrVideo: ImageEncoding?
  public let hdrVideo: HDRVideoImage
  public let framePolicy: ImageCaptureFramePolicy
  public init(
    includeCaptions: Bool = true, minimumOutputHeight: Int? = nil,
    sdrVideo: ImageEncoding? = nil, hdrVideo: HDRVideoImage = .preserve(nil),
    framePolicy: ImageCaptureFramePolicy = .currentPlaybackFrame
  ) {
    self.includeCaptions = includeCaptions
    self.minimumOutputHeight = minimumOutputHeight
    self.sdrVideo = sdrVideo
    self.hdrVideo = hdrVideo
    self.framePolicy = framePolicy
  }
  func validate() throws {
    if let minimumOutputHeight, !(1...2160).contains(minimumOutputHeight) {
      throw ImageCaptureFailure.invalidRequest
    }
    let hdrEncoding: ImageEncoding? =
      switch hdrVideo {
      case .preserve(.heif(let quality)?): .heif(quality: quality)
      case .preserve(nil): nil
      case .sdr(let encoding): encoding
      }
    for encoding in [sdrVideo, hdrEncoding] {
      switch encoding {
      case .jpeg(let quality), .heif(let quality):
        guard quality.isFinite, (0...1).contains(quality) else {
          throw ImageCaptureFailure.invalidRequest
        }
      case .png, nil: break
      }
    }
  }
  func plan(transfer: UInt16) -> (ImageOutputColor, ImageEncoding?) {
    guard transfer == 16 || transfer == 18 else { return (.sRGB, sdrVideo) }
    let pq = transfer == 16
    switch hdrVideo {
    case .preserve(.heif(let quality)?): return (pq ? .pq : .hlg, .heif(quality: quality))
    case .preserve(nil): return (pq ? .pq : .hlg, nil)
    case .sdr(let encoding): return (pq ? .sRGBMappedFromPQ : .sRGBMappedFromHLG, encoding)
    }
  }
}
public enum ImageCaptureColorField: String, Sendable, Hashable {
  case primaries, transfer, matrix, range
}

/// CICP codes and the CoreVideo storage range used to interpret the captured pixels.
public struct CapturedImageColorInterpretation: Sendable, Equatable {
  public let primaries, transfer, matrix: UInt16
  public let range: UInt8
  public let inferredFields, conflictingFields: Set<ImageCaptureColorField>
}

public struct CapturedImageMetadata: Sendable {
  public let identity: PresentationIdentity
  public let output: CaptionOutputID
  public let frameEvidence: ImageCaptureFrameEvidence
  public let captionStatus: ImageCaptureCaptionStatus
  public let videoObservation: VideoObservationStamp
  public let captionObservation: VideoObservationStamp?
  public let pixelWidth: Int
  public let pixelHeight: Int
  public let sourceVideoMetadata: TrackVideoMetadata
  public let colorInterpretation: CapturedImageColorInterpretation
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
  let frameEvidence: ImageCaptureFrameEvidence
  let captionStatus: ImageCaptureCaptionStatus
  let videoObservation: VideoObservationStamp
  let captions: AppliedCaptionSnapshot?
  let captionObservation: VideoObservationStamp?
  let lease: PresentationLease
  init(
    sample: CMSampleBuffer, pixelBuffer: CVPixelBuffer, observed: ObservedVideo,
    captions: AppliedCaptionSnapshot?, captionObservation: VideoObservationStamp?,
    lease: PresentationLease, captionStatus: ImageCaptureCaptionStatus? = nil
  ) {
    self.sample = sample
    self.pixelBuffer = pixelBuffer
    identity = observed.identity
    output = observed.output
    frameEvidence = observed.evidence
    self.captionStatus =
      captionStatus
      ?? (captions.map {
        $0.image == nil ? .absent : .applied
      } ?? .notRequested)
    videoObservation = observed.stamp
    self.captions = captions
    self.captionObservation = captionObservation
    self.lease = lease
  }
}
