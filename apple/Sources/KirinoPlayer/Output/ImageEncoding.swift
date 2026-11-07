// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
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
        bitsPerComponent: color == .hlg ? 10 : 8,
        bitsPerPixel: 32, bytesPerRow: layout.rowBytes, space: colorSpace,
        bitmapInfo: color == .hlg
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

private final class ImageEncodingSink {
  private var pointer: UnsafeMutableRawPointer?
  private let capacity: Int
  private let lease: PresentationLease
  private var count = 0
  private(set) var exceeded = false
  init(capacity: Int, lease: PresentationLease) throws {
    guard let pointer = malloc(capacity) else { throw ImageCaptureFailure.limit }
    self.pointer = pointer
    self.capacity = capacity
    self.lease = lease
  }
  deinit { free(pointer) }
  private func append(_ bytes: UnsafeRawPointer, count size: Int) -> Int {
    guard size >= 0, size <= capacity - count, let pointer else {
      exceeded = true
      return 0
    }
    memcpy(pointer.advanced(by: count), bytes, size)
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
    let sink = try ImageEncodingSink(capacity: capacity, lease: lease)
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
}
