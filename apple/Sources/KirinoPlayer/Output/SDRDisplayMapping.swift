// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import IOSurface

/// How the normal display shows HLG video while its screen cannot show HDR.
public enum SDRDisplayMapping: Sendable, Equatable {
  /// The OS tone maps the video.
  case system
  /// The library maps the video with the fixed curve of the image capture's `.sdr`.
  case fixedCurve
}
public enum SDRDisplayMappingUnavailable: Sendable, Equatable {
  case gpuUnavailable, gpuFailure, resourceLimit
}
public enum SDRDisplayMappingState: Sendable, Equatable {
  /// Video reaches the display unchanged.
  case inactive
  /// HLG video is mapped before it reaches the display.
  case active
  /// `fixedCurve` was chosen for an SDR screen, but mapping failed and the OS tone maps.
  case unavailable(SDRDisplayMappingUnavailable)
}
/// Whether the screen showing the video can show HDR, judged by its potential EDR headroom.
enum DisplayDynamicRange: Sendable, Equatable {
  case hdr, sdr, unknown
  init(potentialHeadroom: Double) { self = potentialHeadroom > 1 ? .hdr : .sdr }
}

/// A sample handed between the output actor and the converter; neither mutates it.
struct DisplaySample: @unchecked Sendable {
  let sample: CMSampleBuffer
}

/// Maps HLG samples for an SDR screen into pooled 8-bit SDR buffers. Each mapped
/// surface records the IOSurface ID of its source so that display observation still
/// identifies the original sample.
final class SDRDisplayConverter: @unchecked Sendable {
  static var sourceSurfaceKey: CFString { "org.libkirino.source-surface" as CFString }
  enum Failure: Error, Equatable {
    case busy
    case unavailable(SDRDisplayMappingUnavailable)
  }
  /// The renderer held at most 8 queued frames while paused (measured at 1080p, 4K
  /// and 8K); with the displayed and the in-flight frame that is 10 buffers.
  static let maxBuffers = 10
  private let maxBytes: Int
  private let lock = NSLock()
  private var pool: (width: Int, height: Int, pool: CVPixelBufferPool, count: Int)?
  init(maxBytes: Int) { self.maxBytes = maxBytes }

  static func isHLG(_ sample: CMSampleBuffer) -> Bool {
    guard let pixel = CMSampleBufferGetImageBuffer(sample) else { return false }
    return CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String
      == kCVImageBufferTransferFunction_ITU_R_2100_HLG as String
  }

  func convert(_ value: DisplaySample) async throws -> DisplaySample {
    let sample = value.sample
    guard let source = CMSampleBufferGetImageBuffer(sample),
      let sourceSurface = CVPixelBufferGetIOSurface(source)?.takeUnretainedValue()
    else { throw Failure.unavailable(.gpuFailure) }
    let destination = try buffer(
      width: CVPixelBufferGetWidth(source), height: CVPixelBufferGetHeight(source))
    let mapper: HLGToSDRMapper
    do { mapper = try HLGToSDRMapper.shared() } catch {
      throw Failure.unavailable(.gpuUnavailable)
    }
    do { try await mapper.map(source, into: destination) } catch {
      throw Failure.unavailable(.gpuFailure)
    }
    guard let surface = CVPixelBufferGetIOSurface(destination)?.takeUnretainedValue() else {
      throw Failure.unavailable(.gpuFailure)
    }
    IOSurfaceSetValue(
      surface, Self.sourceSurfaceKey, NSNumber(value: IOSurfaceGetID(sourceSurface)))
    return DisplaySample(sample: try Self.sample(destination, timedLike: sample))
  }

  private func buffer(width: Int, height: Int) throws -> CVPixelBuffer {
    let entry = try lock.withLock { () throws -> (CVPixelBufferPool, Int) in
      if let pool, pool.width == width, pool.height == height {
        return (pool.pool, pool.count)
      }
      let bytes = width * height * 3 / 2
      let count = min(Self.maxBuffers, maxBytes / max(1, bytes))
      guard count >= 2 else { throw Failure.unavailable(.resourceLimit) }
      var created: CVPixelBufferPool?
      let attributes: [CFString: Any] = [
        kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        kCVPixelBufferWidthKey: width, kCVPixelBufferHeightKey: height,
        kCVPixelBufferIOSurfacePropertiesKey: [:] as CFDictionary,
        kCVPixelBufferMetalCompatibilityKey: true,
      ]
      guard
        CVPixelBufferPoolCreate(nil, nil, attributes as CFDictionary, &created)
          == kCVReturnSuccess, let created
      else { throw Failure.unavailable(.resourceLimit) }
      pool = (width, height, created, count)
      return (created, count)
    }
    var pixel: CVPixelBuffer?
    let status = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
      nil, entry.0, [kCVPixelBufferPoolAllocationThresholdKey: entry.1] as CFDictionary,
      &pixel)
    if status == kCVReturnWouldExceedAllocationThreshold { throw Failure.busy }
    guard status == kCVReturnSuccess, let pixel else {
      throw Failure.unavailable(.resourceLimit)
    }
    return pixel
  }

  private static func sample(_ pixel: CVPixelBuffer, timedLike original: CMSampleBuffer) throws
    -> CMSampleBuffer
  {
    var description: CMVideoFormatDescription?
    var timing = CMSampleTimingInfo()
    guard
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescriptionOut: &description) == noErr,
      let description,
      CMSampleBufferGetSampleTimingInfo(original, at: 0, timingInfoOut: &timing) == noErr
    else { throw Failure.unavailable(.gpuFailure) }
    var result: CMSampleBuffer?
    guard
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescription: description,
        sampleTiming: &timing, sampleBufferOut: &result) == noErr,
      let result
    else { throw Failure.unavailable(.gpuFailure) }
    if let from =
      (CMSampleBufferGetSampleAttachmentsArray(original, createIfNecessary: false)
      as? [NSDictionary])?.first,
      let to =
        (CMSampleBufferGetSampleAttachmentsArray(result, createIfNecessary: true)
        as? [NSMutableDictionary])?.first
    {
      to.addEntries(from: from as! [AnyHashable: Any])
    }
    return result
  }
}
