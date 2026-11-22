// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreImage
import Foundation
import ImageIO

final class ImageRasterOwner {
  let pointer: UnsafeMutableRawPointer
  let count: Int
  let lease: PresentationLease
  init(count: Int, lease: PresentationLease) throws {
    guard let pointer = calloc(1, count) else { throw ImageCaptureFailure.limit }
    self.pointer = pointer
    self.count = count
    self.lease = lease
  }
  deinit { free(pointer) }
  func image(layout: ImageOutputLayout, color: ImageOutputColor, colorSpace: CGColorSpace)
    throws -> CGImage
  {
    let reference = Unmanaged.passRetained(self)
    guard
      let provider = CGDataProvider(
        dataInfo: reference.toOpaque(), data: pointer,
        size: count,
        releaseData: { info, _, _ in
          if let info { Unmanaged<ImageRasterOwner>.fromOpaque(info).release() }
        })
    else {
      reference.release()
      throw ImageCaptureFailure.encodingFailed
    }
    guard
      let image = CGImage(
        width: layout.width, height: layout.height,
        bitsPerComponent: color.isHDR ? 10 : 8,
        bitsPerPixel: 32, bytesPerRow: layout.rowBytes, space: colorSpace,
        bitmapInfo: color.isHDR
          ? CGBitmapInfo(
            rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue
              | CGBitmapInfo.byteOrder32Little.rawValue
              | CGImagePixelFormatInfo.RGB101010.rawValue)
          : CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
    else { throw ImageCaptureFailure.encodingFailed }
    return image
  }
}

/// Grows its storage and the lease with the bytes written, up to `capacity`.
private final class ImageEncodingSink {
  private var pointer: UnsafeMutableRawPointer?
  private let capacity: Int
  private let lease: PresentationLease
  private let reservedBefore: Int
  private var count = 0, allocated = 0
  private(set) var exceeded = false
  init(capacity: Int, lease: PresentationLease) {
    self.capacity = capacity
    self.lease = lease
    reservedBefore = lease.reservedBytes
  }
  deinit { free(pointer) }
  func append(_ bytes: UnsafeRawPointer, count size: Int) -> Int {
    guard size >= 0, size <= capacity - count else {
      exceeded = true
      return 0
    }
    if count + size > allocated {
      let next = min(capacity, max(count + size, allocated * 2, 65_536))
      guard (try? lease.adjust(to: reservedBefore + next)) != nil,
        let grown = realloc(pointer, next)
      else {
        exceeded = true
        return 0
      }
      pointer = grown
      allocated = next
    }
    memcpy(pointer!.advanced(by: count), bytes, size)
    count += size
    return size
  }
  func consumer() throws -> CGDataConsumer {
    let reference = Unmanaged.passRetained(self)
    var callbacks = CGDataConsumerCallbacks(
      putBytes: { info, bytes, count in
        guard let info else { return 0 }
        return Unmanaged<ImageEncodingSink>.fromOpaque(info).takeUnretainedValue()
          .append(bytes, count: count)
      },
      releaseConsumer: { info in
        if let info { Unmanaged<ImageEncodingSink>.fromOpaque(info).release() }
      })
    guard let consumer = CGDataConsumer(info: reference.toOpaque(), cbks: &callbacks) else {
      reference.release()
      throw ImageCaptureFailure.encodingFailed
    }
    return consumer
  }
  func data() throws -> Data {
    guard let pointer, count > 0 else { throw ImageCaptureFailure.encodingFailed }
    self.pointer = nil
    try? lease.adjust(to: reservedBefore + count)
    return Data(
      bytesNoCopy: pointer, count: count,
      deallocator: .custom { [lease] data, _ in
        free(data)
        withExtendedLifetime(lease) {}
      })
  }
}

enum ImageEncoder {
  static func capacity(for layout: ImageOutputLayout) -> Int {
    layout.byteCount + layout.byteCount / 64 + 65_536
  }
  static func encode(
    _ image: CGImage, encoding: ImageEncoding, capacity: Int,
    lease: PresentationLease
  ) throws -> Data {
    let sink = ImageEncodingSink(capacity: capacity, lease: lease)
    let type: CFString
    var properties: CFDictionary?
    switch encoding {
    case .png: type = "public.png" as CFString
    case .jpeg(let quality):
      type = "public.jpeg" as CFString
      properties = [kCGImageDestinationLossyCompressionQuality: quality] as CFDictionary
    case .heif(let quality):
      type = "public.heic" as CFString
      properties = [kCGImageDestinationLossyCompressionQuality: quality] as CFDictionary
    }
    guard
      let destination = CGImageDestinationCreateWithDataConsumer(
        try sink.consumer(), type, 1, nil)
    else { throw ImageCaptureFailure.encodingFailed }
    CGImageDestinationAddImage(destination, image, properties)
    let finished = CGImageDestinationFinalize(destination)
    if sink.exceeded { throw ImageCaptureFailure.limit }
    guard finished else { throw ImageCaptureFailure.encodingFailed }
    return try sink.data()
  }
  /// Encoding the composed CoreImage graph peaked at 316 MiB (HLG) and 230 MiB
  /// (sRGB) for 8K, against 683 MiB and 351 MiB for ImageIO from the raster.
  static func encodeHEIF(
    _ image: CIImage, context: CIContext, color: ImageOutputColor, colorSpace: CGColorSpace,
    quality: Double, capacity: Int, lease: PresentationLease
  ) throws -> Data {
    let options = [
      CIImageRepresentationOption(rawValue: kCGImageDestinationLossyCompressionQuality as String):
        quality
    ]
    let encoded: Data?
    if color.isHDR {
      encoded = try? context.heif10Representation(
        of: image, colorSpace: colorSpace, options: options)
    } else {
      encoded = context.heifRepresentation(
        of: image, format: .RGBA8, colorSpace: colorSpace, options: options)
    }
    guard let encoded, !encoded.isEmpty else { throw ImageCaptureFailure.encodingFailed }
    let sink = ImageEncodingSink(capacity: capacity, lease: lease)
    let written = encoded.withUnsafeBytes { sink.append($0.baseAddress!, count: $0.count) }
    if sink.exceeded || written != encoded.count { throw ImageCaptureFailure.limit }
    return try sink.data()
  }
}
