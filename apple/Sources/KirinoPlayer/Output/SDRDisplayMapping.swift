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
/// How bright captions are drawn above HLG video on an HDR screen. SDR video and SDR
/// screens always use SDR white.
public enum HDRCaptionBrightness: Sendable, Equatable {
  case sdrWhite
  /// Multiplies caption pixels by a gain of at least 1 over SDR white. Bright picture
  /// content sits above SDR white, so SDR-white captions can look dull beside HLG video.
  case scaled(Double)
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

/// Maps HLG samples for an SDR screen into a ring of 8-bit SDR surfaces. Each mapped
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

  /// A surface whose textures are made once. Each frame wraps it in a new pixel buffer;
  /// a live pixel buffer and a compositor reading the surface both raise its IOSurface
  /// use count, and the textures do not, so a use count of zero means the slot is free.
  private struct Slot {
    let surface: IOSurface
    let planes: HLGToSDRMapper.Planes
  }

  private let maxBytes: Int
  private let lock = NSLock()
  private var ring: (width: Int, height: Int, count: Int, slots: [Slot])?
  private var description: CMVideoFormatDescription?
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
    let mapper: HLGToSDRMapper
    do { mapper = try HLGToSDRMapper.shared() } catch {
      throw Failure.unavailable(.gpuUnavailable)
    }
    let (destination, planes) = try lease(
      width: CVPixelBufferGetWidth(source), height: CVPixelBufferGetHeight(source),
      mapper: mapper)
    do { try await mapper.map(source, into: destination, planes: planes) } catch {
      throw Failure.unavailable(.gpuFailure)
    }
    guard let surface = CVPixelBufferGetIOSurface(destination)?.takeUnretainedValue() else {
      throw Failure.unavailable(.gpuFailure)
    }
    IOSurfaceSetValue(
      surface, Self.sourceSurfaceKey, NSNumber(value: IOSurfaceGetID(sourceSurface)))
    return DisplaySample(sample: try mappedSample(destination, timedLike: sample))
  }

  private func lease(width: Int, height: Int, mapper: HLGToSDRMapper) throws
    -> (CVPixelBuffer, HLGToSDRMapper.Planes)
  {
    // The wrapper is made under the lock so that the slot is in use before another
    // conversion looks for a free one.
    try lock.withLock { () throws -> (CVPixelBuffer, HLGToSDRMapper.Planes) in
      if ring?.width != width || ring?.height != height {
        let bytes = width * height * 3 / 2
        let count = min(Self.maxBuffers, maxBytes / max(1, bytes))
        guard count >= 2 else { throw Failure.unavailable(.resourceLimit) }
        ring = (width, height, count, [])
        description = nil
      }
      let slot: Slot
      if let free = ring!.slots.first(where: { IOSurfaceGetUseCount($0.surface) == 0 }) {
        slot = free
      } else {
        guard ring!.slots.count < ring!.count else { throw Failure.busy }
        slot = try Self.slot(width: width, height: height, mapper: mapper)
        ring!.slots.append(slot)
      }
      var created: Unmanaged<CVPixelBuffer>?
      guard
        CVPixelBufferCreateWithIOSurface(nil, slot.surface, nil, &created)
          == kCVReturnSuccess,
        let pixel = created?.takeRetainedValue()
      else { throw Failure.unavailable(.resourceLimit) }
      return (pixel, slot.planes)
    }
  }

  private static func slot(width: Int, height: Int, mapper: HLGToSDRMapper) throws -> Slot {
    var pixel: CVPixelBuffer?
    let attributes: [CFString: Any] = [
      kCVPixelBufferIOSurfacePropertiesKey: [:] as CFDictionary,
      kCVPixelBufferMetalCompatibilityKey: true,
    ]
    guard
      CVPixelBufferCreate(
        nil, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        attributes as CFDictionary, &pixel) == kCVReturnSuccess,
      let pixel, let surface = CVPixelBufferGetIOSurface(pixel)?.takeUnretainedValue()
    else { throw Failure.unavailable(.resourceLimit) }
    do { return Slot(surface: surface, planes: try mapper.planes(of: pixel)) } catch {
      throw Failure.unavailable(.gpuFailure)
    }
  }

  private func mappedSample(_ pixel: CVPixelBuffer, timedLike original: CMSampleBuffer) throws
    -> CMSampleBuffer
  {
    let description = try lock.withLock { () throws -> CMVideoFormatDescription in
      if let description = self.description,
        CMVideoFormatDescriptionMatchesImageBuffer(description, imageBuffer: pixel)
      {
        return description
      }
      var made: CMVideoFormatDescription?
      guard
        CMVideoFormatDescriptionCreateForImageBuffer(
          allocator: nil, imageBuffer: pixel, formatDescriptionOut: &made) == noErr,
        let made
      else { throw Failure.unavailable(.gpuFailure) }
      self.description = made
      return made
    }
    var timing = CMSampleTimingInfo()
    guard CMSampleBufferGetSampleTimingInfo(original, at: 0, timingInfoOut: &timing) == noErr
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
