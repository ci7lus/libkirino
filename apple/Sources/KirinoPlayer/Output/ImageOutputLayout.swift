// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge

struct ImageOutputLayout {
  let width, height, rowBytes, byteCount: Int
  static func make(width: Int, height: Int, sarNumerator: UInt64, sarDenominator: UInt64) throws
    -> Self
  {
    guard width > 0, height > 0, sarNumerator > 0, sarDenominator > 0 else {
      throw ImageCaptureFailure.invalidRequest
    }
    let product = UInt64(width).multipliedFullWidth(by: sarNumerator)
    guard product.high < sarDenominator else { throw ImageCaptureFailure.limit }
    let divided = sarDenominator.dividingFullWidth(product)
    let threshold = sarDenominator / 2 + sarDenominator % 2
    let (rounded, overflow) = divided.quotient.addingReportingOverflow(
      divided.remainder >= threshold ? 1 : 0)
    let output = max(1, rounded)
    guard !overflow, output <= 8192, height <= 8192,
      output <= 8192 * 4320 / UInt64(height)
    else { throw ImageCaptureFailure.limit }
    let outputWidth = Int(output)
    return Self(
      width: outputWidth, height: height, rowBytes: outputWidth * 4,
      byteCount: outputWidth * height * 4)
  }
  static func make(aperture: CGRect, sarNumerator: UInt64, sarDenominator: UInt64) throws -> Self {
    guard aperture.width > 0, aperture.height > 0, aperture.width.isFinite,
      aperture.height.isFinite
    else { throw ImageCaptureFailure.invalidRequest }
    guard aperture.width <= 8192, aperture.height <= 8192 else {
      throw ImageCaptureFailure.limit
    }
    if aperture.width.rounded() == aperture.width {
      return try make(
        width: Int(aperture.width), height: Int(aperture.height.rounded()),
        sarNumerator: sarNumerator, sarDenominator: sarDenominator)
    }
    guard sarDenominator > 0, sarNumerator > 0 else { throw ImageCaptureFailure.invalidRequest }
    let width = max(
      1, (aperture.width * Double(sarNumerator) / Double(sarDenominator)).rounded())
    guard width.isFinite, width <= 8192 else { throw ImageCaptureFailure.limit }
    return try make(
      width: Int(width), height: Int(aperture.height.rounded()),
      sarNumerator: 1, sarDenominator: 1)
  }
}

enum ImageVideoMetadata {
  static func sourceMetadata(_ sample: CMSampleBuffer) throws -> (TrackVideoMetadata, CGRect) {
    var original = KirinoAppleVideoSourceMetadata()
    let status = kirino_apple_video_source_metadata(sample, &original)
    if status == KIRINO_OK { return (TrackVideoMetadata(original.video), original.clean_aperture) }
    guard status == KIRINO_AGAIN,
      let pixel = CMSampleBufferGetImageBuffer(sample),
      let format = CMSampleBufferGetFormatDescription(sample)
    else { throw ImageCaptureFailure.invalidRequest }
    return (
      try read(pixel).0,
      CMVideoFormatDescriptionGetCleanAperture(format, originIsAtTopLeft: true)
    )
  }
  static func pixelAspectRatio(_ pixel: CVPixelBuffer) throws -> (UInt64, UInt64) {
    var numerator: UInt64 = 1
    var denominator: UInt64 = 1
    if let sar = CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil)
      as? [String: NSNumber]
    {
      guard let n = sar[kCVImageBufferPixelAspectRatioHorizontalSpacingKey as String],
        let d = sar[kCVImageBufferPixelAspectRatioVerticalSpacingKey as String],
        n.doubleValue.isFinite, d.doubleValue.isFinite,
        n.doubleValue >= 1, d.doubleValue >= 1,
        n.doubleValue <= Double(Int32.max), d.doubleValue <= Double(Int32.max),
        n.doubleValue.rounded() == n.doubleValue, d.doubleValue.rounded() == d.doubleValue
      else { throw ImageCaptureFailure.invalidRequest }
      numerator = n.uint64Value
      denominator = d.uint64Value
    }
    return (numerator, denominator)
  }
  static func read(_ pixel: CVPixelBuffer) throws -> (TrackVideoMetadata, UInt64, UInt64) {
    let raw =
      CVBufferCopyAttachment(pixel, "org.libkirino.video-format" as CFString, nil)
      as? [String: NSNumber]
    func code(_ key: CFString, _ convert: (CFString) -> Int32) throws -> Int32 {
      guard let text = CVBufferCopyAttachment(pixel, key, nil) as? String else {
        throw ImageCaptureFailure.unsupportedColorMetadata
      }
      return convert(text as CFString)
    }
    let primaries = try code(
      kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString)
    let transfer = try code(
      kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString)
    let matrix = try code(
      kCVImageBufferYCbCrMatrixKey, CVYCbCrMatrixGetIntegerCodePointForString)
    guard [1, 5, 6, 9].contains(primaries), [1, 6, 13, 14, 15, 18].contains(transfer),
      [1, 5, 6, 9].contains(matrix)
    else { throw ImageCaptureFailure.unsupportedColorMetadata }
    // Transfers 6, 14 and 15 use the BT.709 function, which CoreVideo names as 1.
    func function(_ code: Int32) -> Int32 { [6, 14, 15].contains(code) ? 1 : code }
    for (key, value, same) in [
      ("primaries", primaries, { (a: Int32, b: Int32) in a == b }),
      ("transfer", transfer, { function($0) == function($1) }),
      ("matrix", matrix, { (a: Int32, b: Int32) in a == b }),
    ] {
      if let original = raw?[key], !same(original.int32Value, value) {
        throw ImageCaptureFailure.unsupportedColorMetadata
      }
    }
    let format = CVPixelBufferGetPixelFormatType(pixel)
    let full =
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
      || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
    let range: UInt8 = full ? 2 : 1
    if let original = raw?["range"], original.uint8Value != range {
      throw ImageCaptureFailure.unsupportedColorMetadata
    }
    let (numerator, denominator) = try pixelAspectRatio(pixel)
    var metadata = KirinoVideoMetadata()
    metadata.width = Int32(CVPixelBufferGetWidth(pixel))
    metadata.height = Int32(CVPixelBufferGetHeight(pixel))
    let hasSAR = CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil) != nil
    metadata.sar_num = hasSAR ? Int32(numerator) : 0
    metadata.sar_den = hasSAR ? Int32(denominator) : 0
    metadata.color_primaries = UInt16(primaries)
    metadata.transfer_characteristics = UInt16(transfer)
    metadata.matrix_coefficients = UInt16(matrix)
    metadata.color_range = range
    metadata.dimensions_evidence = KIRINO_EVIDENCE_DECODED
    metadata.sar_evidence = hasSAR ? KIRINO_EVIDENCE_DECODED : KIRINO_EVIDENCE_UNKNOWN
    metadata.color_evidence = KIRINO_EVIDENCE_DECODED
    return (TrackVideoMetadata(metadata), numerator, denominator)
  }
}
