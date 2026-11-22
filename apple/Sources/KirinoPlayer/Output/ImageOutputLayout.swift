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
  private static func videoFormat(_ pixel: CVPixelBuffer) -> [String: NSNumber]? {
    CVBufferCopyAttachment(pixel, "org.libkirino.video-format" as CFString, nil)
      as? [String: NSNumber]
  }

  private static func declared(_ raw: [String: NSNumber]?, _ field: ImageCaptureColorField)
    -> UInt16?
  {
    guard let code = raw?[field.rawValue]?.intValue, let value = UInt16(exactly: code),
      value != 0, field == .range || value != 2
    else { return nil }
    return value
  }

  private static func tagged(_ pixel: CVPixelBuffer, _ field: ImageCaptureColorField) -> UInt16? {
    let key: CFString
    let convert: (CFString) -> Int32
    switch field {
    case .primaries:
      key = kCVImageBufferColorPrimariesKey
      convert = CVColorPrimariesGetIntegerCodePointForString
    case .transfer:
      key = kCVImageBufferTransferFunctionKey
      convert = CVTransferFunctionGetIntegerCodePointForString
    case .matrix:
      key = kCVImageBufferYCbCrMatrixKey
      convert = CVYCbCrMatrixGetIntegerCodePointForString
    case .range:
      let format = CVPixelBufferGetPixelFormatType(pixel)
      switch format {
      case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
        return 1
      case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
        return 2
      default: return nil
      }
    }
    guard let value = CVBufferCopyAttachment(pixel, key, nil) as? String,
      let code = UInt16(exactly: convert(value as CFString)), code != 0, code != 2
    else { return nil }
    return code
  }

  private static func canonical(_ code: UInt16, _ field: ImageCaptureColorField) -> UInt16 {
    switch (field, code) {
    case (.matrix, 5): return 6
    case (.transfer, 6), (.transfer, 14), (.transfer, 15): return 1
    default: return code
    }
  }

  static func resolveColor(_ sample: CMSampleBuffer) throws -> CapturedImageColorInterpretation {
    guard let pixel = CMSampleBufferGetImageBuffer(sample) else {
      throw ImageCaptureFailure.unsupportedPixelFormat
    }
    return try resolveColor(pixel)
  }

  static func resolveColor(_ pixel: CVPixelBuffer) throws -> CapturedImageColorInterpretation {
    let raw = videoFormat(pixel)
    var inferred: Set<ImageCaptureColorField> = []
    var conflicts: Set<ImageCaptureColorField> = []
    func choose(_ field: ImageCaptureColorField) -> UInt16? {
      let original = declared(raw, field)
      let attached = tagged(pixel, field)
      if let original, let attached, canonical(original, field) != canonical(attached, field) {
        conflicts.insert(field)
      }
      if field == .range {
        if original == nil, attached != nil { inferred.insert(field) }
        return attached
      }
      if original == nil && (attached == nil || raw?[field.rawValue] != nil) {
        inferred.insert(field)
      }
      return original ?? attached
    }

    guard let range = choose(.range) else { throw ImageCaptureFailure.unsupportedPixelFormat }
    let transfer = choose(.transfer) ?? 1
    let declaredPrimaries = choose(.primaries)
    let declaredMatrix = choose(.matrix)
    let hdr = transfer == 16 || transfer == 18
    let matrix = declaredMatrix ?? (hdr ? 9 : declaredPrimaries ?? 1)
    let primaries = declaredPrimaries ?? (hdr ? 9 : matrix)
    guard [1, 5, 6, 9].contains(primaries), [1, 5, 6, 9].contains(matrix),
      [1, 6, 11, 13, 14, 15, 16, 18].contains(transfer)
    else { throw ImageCaptureFailure.unsupportedColorMetadata }
    if hdr {
      let format = CVPixelBufferGetPixelFormatType(pixel)
      guard primaries == 9, matrix == 9,
        format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
          || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
      else { throw ImageCaptureFailure.unsupportedColorMetadata }
    }
    return CapturedImageColorInterpretation(
      primaries: primaries, transfer: transfer, matrix: matrix, range: UInt8(range),
      inferredFields: inferred, conflictingFields: conflicts)
  }

  static func apply(_ color: CapturedImageColorInterpretation, to pixel: CVPixelBuffer) {
    let tags = [
      (
        kCVImageBufferColorPrimariesKey,
        CVColorPrimariesGetStringForIntegerCodePoint(Int32(color.primaries))
      ),
      (
        kCVImageBufferTransferFunctionKey,
        CVTransferFunctionGetStringForIntegerCodePoint(Int32(canonical(color.transfer, .transfer)))
      ),
      (
        kCVImageBufferYCbCrMatrixKey,
        CVYCbCrMatrixGetStringForIntegerCodePoint(Int32(canonical(color.matrix, .matrix)))
      ),
    ]
    for (key, tag) in tags {
      if let value = tag?.takeUnretainedValue() {
        CVBufferSetAttachment(pixel, key, value, .shouldPropagate)
      }
    }
  }

  static func read(_ pixel: CVPixelBuffer) throws -> (TrackVideoMetadata, UInt64, UInt64) {
    let raw = videoFormat(pixel)
    func original(_ field: ImageCaptureColorField) -> UInt16 {
      raw?[field.rawValue] == nil ? tagged(pixel, field) ?? 0 : declared(raw, field) ?? 0
    }
    let (numerator, denominator) = try pixelAspectRatio(pixel)
    var metadata = KirinoVideoMetadata()
    metadata.width = Int32(CVPixelBufferGetWidth(pixel))
    metadata.height = Int32(CVPixelBufferGetHeight(pixel))
    let hasSAR = CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil) != nil
    metadata.sar_num = hasSAR ? Int32(numerator) : 0
    metadata.sar_den = hasSAR ? Int32(denominator) : 0
    metadata.color_primaries = original(.primaries)
    metadata.transfer_characteristics = original(.transfer)
    metadata.matrix_coefficients = original(.matrix)
    metadata.color_range = UInt8(clamping: original(.range))
    metadata.dimensions_evidence = KIRINO_EVIDENCE_DECODED
    metadata.sar_evidence = hasSAR ? KIRINO_EVIDENCE_DECODED : KIRINO_EVIDENCE_UNKNOWN
    metadata.color_evidence =
      metadata.color_primaries != 0 || metadata.transfer_characteristics != 0
        || metadata.matrix_coefficients != 0
      ? KIRINO_EVIDENCE_DECODED : KIRINO_EVIDENCE_UNKNOWN
    return (TrackVideoMetadata(metadata), numerator, denominator)
  }
}
