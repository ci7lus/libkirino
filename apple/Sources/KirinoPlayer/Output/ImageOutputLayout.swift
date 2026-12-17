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
  static func make(
    aperture: CGRect, sarNumerator: UInt64, sarDenominator: UInt64,
    minimumOutputHeight: Int? = nil
  ) throws -> Self {
    guard aperture.width > 0, aperture.height > 0, aperture.width.isFinite,
      aperture.height.isFinite
    else { throw ImageCaptureFailure.invalidRequest }
    guard aperture.width <= 8192, aperture.height <= 8192 else {
      throw ImageCaptureFailure.limit
    }
    if let minimumOutputHeight, CGFloat(minimumOutputHeight) > aperture.height.rounded() {
      guard sarNumerator > 0, sarDenominator > 0 else { throw ImageCaptureFailure.invalidRequest }
      // Apply SAR and the export scale before rounding, including for anamorphic SD.
      let width =
        (aperture.width * Double(sarNumerator) * Double(minimumOutputHeight)
        / (aperture.height * Double(sarDenominator))).rounded()
      guard width.isFinite, width <= 8192 else { throw ImageCaptureFailure.limit }
      return try make(
        width: max(1, Int(width)), height: minimumOutputHeight,
        sarNumerator: 1, sarDenominator: 1)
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
  private static func colorInput(_ pixel: CVPixelBuffer) throws -> KirinoVideoColorInput {
    var input = KirinoVideoColorInput()
    guard kirino_apple_video_color_read(pixel, &input) == KIRINO_OK else {
      throw ImageCaptureFailure.invalidRequest
    }
    return input
  }

  private static func fields(_ mask: UInt8) -> Set<ImageCaptureColorField> {
    let fields: [(ImageCaptureColorField, UInt8)] = [
      (.primaries, UInt8(KIRINO_VIDEO_COLOR_PRIMARIES)),
      (.transfer, UInt8(KIRINO_VIDEO_COLOR_TRANSFER)),
      (.matrix, UInt8(KIRINO_VIDEO_COLOR_MATRIX)),
      (.range, UInt8(KIRINO_VIDEO_COLOR_RANGE)),
    ]
    return Set(fields.compactMap { mask & $0.1 != 0 ? $0.0 : nil })
  }

  static func resolveColor(_ sample: CMSampleBuffer) throws -> CapturedImageColorInterpretation {
    guard let pixel = CMSampleBufferGetImageBuffer(sample) else {
      throw ImageCaptureFailure.unsupportedPixelFormat
    }
    return try resolveColor(pixel)
  }

  static func resolveColor(_ pixel: CVPixelBuffer) throws -> CapturedImageColorInterpretation {
    var input = try colorInput(pixel)
    guard input.bit_depth != 0 else { throw ImageCaptureFailure.unsupportedPixelFormat }
    var result = KirinoVideoColorInterpretation()
    guard kirino_video_color_resolve(&input, &result) == KIRINO_OK else {
      throw ImageCaptureFailure.unsupportedColorMetadata
    }
    return CapturedImageColorInterpretation(
      primaries: result.codes.primaries, transfer: result.codes.transfer,
      matrix: result.codes.matrix, range: result.codes.range,
      inferredFields: fields(result.inferred_fields),
      conflictingFields: fields(result.conflicting_fields))
  }

  static func apply(_ color: CapturedImageColorInterpretation, to pixel: CVPixelBuffer) {
    kirino_apple_video_color_apply(
      pixel,
      KirinoVideoColorCodes(
        primaries: color.primaries, transfer: color.transfer,
        matrix: color.matrix, range: color.range), false)
  }

  static func read(_ pixel: CVPixelBuffer) throws -> (TrackVideoMetadata, UInt64, UInt64) {
    let input = try colorInput(pixel)
    func original(_ field: UInt8, _ declared: UInt16, _ attached: UInt16) -> UInt16 {
      input.declared_fields & field != 0 ? declared : attached
    }
    let (numerator, denominator) = try pixelAspectRatio(pixel)
    var metadata = KirinoVideoMetadata()
    metadata.width = Int32(CVPixelBufferGetWidth(pixel))
    metadata.height = Int32(CVPixelBufferGetHeight(pixel))
    let hasSAR = CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil) != nil
    metadata.sar_num = hasSAR ? Int32(numerator) : 0
    metadata.sar_den = hasSAR ? Int32(denominator) : 0
    metadata.color_primaries = original(
      UInt8(KIRINO_VIDEO_COLOR_PRIMARIES), input.declared.primaries, input.attached.primaries)
    metadata.transfer_characteristics = original(
      UInt8(KIRINO_VIDEO_COLOR_TRANSFER), input.declared.transfer, input.attached.transfer)
    metadata.matrix_coefficients = original(
      UInt8(KIRINO_VIDEO_COLOR_MATRIX), input.declared.matrix, input.attached.matrix)
    metadata.color_range = UInt8(
      original(
        UInt8(KIRINO_VIDEO_COLOR_RANGE), UInt16(input.declared.range), UInt16(input.attached.range))
    )
    metadata.dimensions_evidence = KIRINO_EVIDENCE_DECODED
    metadata.sar_evidence = hasSAR ? KIRINO_EVIDENCE_DECODED : KIRINO_EVIDENCE_UNKNOWN
    metadata.color_evidence =
      metadata.color_primaries != 0 || metadata.transfer_characteristics != 0
        || metadata.matrix_coefficients != 0
      ? KIRINO_EVIDENCE_DECODED : KIRINO_EVIDENCE_UNKNOWN
    return (TrackVideoMetadata(metadata), numerator, denominator)
  }
}
