// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import XCTest

@testable import KirinoPlayer

enum YUVReference {
  static func sample(depth: Int, full: Bool, matrix: Int) throws -> CMSampleBuffer {
    let format =
      depth == 10
      ? (full
        ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
        : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
      : (full
        ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
        : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
    let sample = try ImageSamples.video(width: 8, height: 6, pixelFormat: format)
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVBufferSetAttachment(
      pixel, kCVImageBufferYCbCrMatrixKey,
      matrix == 1
        ? kCVImageBufferYCbCrMatrix_ITU_R_709_2 : kCVImageBufferYCbCrMatrix_ITU_R_601_4,
      .shouldPropagate)
    CVBufferSetAttachment(
      pixel, kCVImageBufferChromaLocationTopFieldKey,
      kCVImageBufferChromaLocation_Left, .shouldPropagate)
    CVPixelBufferLockBaseAddress(pixel, [])
    for plane in 0..<2 {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
      let bytes =
        CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
        * CVPixelBufferGetHeightOfPlane(pixel, plane)
      if depth == 10 {
        let words = base.assumingMemoryBound(to: UInt16.self)
        for i in 0..<(bytes / 2) { words[i] = UInt16(plane == 0 ? 400 : 512) << 6 }
      } else {
        memset(base, plane == 0 ? 100 : 128, bytes)
      }
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    return sample
  }
  static func overlay(offset: CGPoint = .zero) throws -> CaptionImage {
    let data = rgba()
    let provider = try XCTUnwrap(CGDataProvider(data: data as CFData))
    let image = try XCTUnwrap(
      CGImage(
        width: 8, height: 6, bitsPerComponent: 8, bitsPerPixel: 32,
        bytesPerRow: 32, space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
    return CaptionImage(
      start: .invalid, end: .invalid, size: CGSize(width: 8, height: 6),
      regions: [
        .init(rect: CGRect(origin: offset, size: CGSize(width: 8, height: 6)), image: image)
      ])
  }
  static func rgba() -> Data {
    Data(
      (0..<48).flatMap { index -> [UInt8] in
        let x = index % 8
        let y = index / 8
        let alpha: UInt8 = x == 0 || y == 0 ? 0 : x == 3 ? 128 : 255
        return [alpha, 0, 0, alpha]
      })
  }
  static func codes(_ sample: CMSampleBuffer, plane: Int, depth: Int) throws -> [Int] {
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    CVPixelBufferLockBaseAddress(pixel, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
    let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
    let row = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
    let width = CVPixelBufferGetWidthOfPlane(pixel, plane) * (plane == 0 ? 1 : 2)
    return (0..<CVPixelBufferGetHeightOfPlane(pixel, plane)).flatMap { y in
      (0..<width).map { x in
        depth == 10
          ? Int(base.advanced(by: y * row).assumingMemoryBound(to: UInt16.self)[x] >> 6)
          : Int(base.advanced(by: y * row).assumingMemoryBound(to: UInt8.self)[x])
      }
    }
  }
  static func expected(
    depth: Int, full: Bool, matrix: Int, plane: Int, offset: (Int, Int) = (0, 0)
  ) -> [Int] {
    let kr = matrix == 1 ? 0.2126 : 0.299
    let kb = matrix == 1 ? 0.0722 : 0.114
    let multiplier = depth == 10 ? 4.0 : 1.0
    let maximum = depth == 10 ? 1023.0 : 255.0
    let scale = full ? maximum : (plane == 0 ? 219.0 : 224.0) * multiplier
    let center = plane == 0 ? (full ? 0 : 16 * multiplier) : 128 * multiplier
    let input = (plane == 0 ? 100.0 : 128.0) * multiplier
    let rgba = rgba()
    func alpha(_ x: Int, _ y: Int) -> Double {
      let x = x - offset.0
      let y = y - offset.1
      guard (0..<8).contains(x), (0..<6).contains(y) else { return 0 }
      return Double(rgba[(y * 8 + x) * 4 + 3]) / 255
    }
    return (0..<(plane == 0 ? 6 : 3)).flatMap { y in
      (0..<8).map { x in
        let a: Double
        let coefficient: Double
        if plane == 0 {
          a = alpha(x, y)
          coefficient = kr
        } else {
          let column = (x / 2) * 2
          a = (-1...1).reduce(0.0) { sum, dx in
            let x = min(7, max(0, column + dx))
            let weight = dx == 0 ? 0.5 : 0.25
            return sum + weight * (alpha(x, y * 2) + alpha(x, y * 2 + 1)) / 2
          }
          coefficient = x % 2 == 0 ? -kr / (2 * (1 - kb)) : 0.5
        }
        return Int(
          min(maximum, max(0, input * (1 - a) + (coefficient * scale + center) * a))
            .rounded())
      }
    }
  }
}
