// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import XCTest

/// Uniform 10-bit BT.2020/HLG frames shaped like the BS4K/BS8K decoder output, with
/// optional HDR static metadata, for tests that follow HLG through the outputs.
enum HLGSamples {
  /// SMPTE ST 2086 mastering display colour volume as CoreVideo stores it (24 bytes).
  static let mastering = Data([
    0x84, 0xD0, 0x3E, 0x80, 0x33, 0x90, 0x86, 0xC4, 0x1D, 0x4C, 0x0B, 0xB8,
    0x3D, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x00, 0x32,
  ])
  /// CTA-861.3 content light level: MaxCLL 1000, MaxFALL 400 (4 bytes).
  static let contentLight = Data([0x03, 0xE8, 0x01, 0x90])

  static func sample(
    width: Int = 64, height: Int = 48, full: Bool = false, luma: UInt16 = 400,
    chroma: UInt16 = 512, chromaLocation: CFString = kCVImageBufferChromaLocation_TopLeft,
    hdrMetadata: Bool = true, pts: CMTime = CMTime(value: 7, timescale: 1)
  ) throws -> CMSampleBuffer {
    var made: CVPixelBuffer?
    XCTAssertEqual(
      CVPixelBufferCreate(
        nil, width, height,
        full
          ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
          : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
        [
          kCVPixelBufferIOSurfacePropertiesKey: [:],
          kCVPixelBufferMetalCompatibilityKey: true,
        ] as CFDictionary, &made), kCVReturnSuccess)
    let pixel = try XCTUnwrap(made)
    CVPixelBufferLockBaseAddress(pixel, [])
    for plane in 0..<2 {
      let words = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
        .assumingMemoryBound(to: UInt16.self)
      words.update(
        repeating: (plane == 0 ? luma : chroma) << 6,
        count: CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
          * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2)
    }
    CVPixelBufferUnlockBaseAddress(pixel, [])
    var attachments: [(CFString, CFTypeRef)] = [
      (kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020),
      (kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_2100_HLG),
      (kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020),
      (kCVImageBufferChromaLocationTopFieldKey, chromaLocation),
      (
        kCVImageBufferPixelAspectRatioKey,
        [
          kCVImageBufferPixelAspectRatioHorizontalSpacingKey: 1,
          kCVImageBufferPixelAspectRatioVerticalSpacingKey: 1,
        ] as CFDictionary
      ),
    ]
    if hdrMetadata {
      attachments.append((kCVImageBufferMasteringDisplayColorVolumeKey, mastering as CFData))
      attachments.append((kCVImageBufferContentLightLevelInfoKey, contentLight as CFData))
    }
    for (key, value) in attachments {
      CVBufferSetAttachment(pixel, key, value, .shouldPropagate)
    }
    var description: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescriptionOut: &description), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1001, timescale: 60000), presentationTimeStamp: pts,
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: pixel, formatDescription: try XCTUnwrap(description),
        sampleTiming: &timing, sampleBufferOut: &sample), noErr)
    return try XCTUnwrap(sample)
  }

  static func attachment(_ sample: CMSampleBuffer, _ key: CFString) -> CFTypeRef? {
    CMSampleBufferGetImageBuffer(sample).flatMap { CVBufferCopyAttachment($0, key, nil) }
  }
  static func string(_ sample: CMSampleBuffer, _ key: CFString) -> String? {
    attachment(sample, key) as? String
  }
  static func data(_ sample: CMSampleBuffer, _ key: CFString) -> Data? {
    attachment(sample, key) as? Data
  }
  static func extensionString(_ sample: CMSampleBuffer, _ key: CFString) -> String? {
    CMSampleBufferGetFormatDescription(sample).flatMap {
      CMFormatDescriptionGetExtension($0, extensionKey: key) as? String
    }
  }

  /// Asserts BT.2020 primaries, the HLG transfer and the BT.2020 matrix on the buffer and
  /// its format description, and the HDR static metadata when `hdrMetadata` is set.
  static func assertHLG(
    _ sample: CMSampleBuffer, hdrMetadata: Bool = true, _ message: String = "",
    file: StaticString = #filePath, line: UInt = #line
  ) {
    for (key, value) in [
      (kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020),
      (kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_2100_HLG),
      (kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020),
    ] {
      XCTAssertEqual(
        string(sample, key), value as String, "\(key) \(message)", file: file, line: line)
      XCTAssertEqual(
        extensionString(sample, key), value as String, "description \(key) \(message)",
        file: file, line: line)
    }
    if hdrMetadata {
      XCTAssertEqual(
        data(sample, kCVImageBufferMasteringDisplayColorVolumeKey), mastering, message,
        file: file, line: line)
      XCTAssertEqual(
        data(sample, kCVImageBufferContentLightLevelInfoKey), contentLight, message,
        file: file, line: line)
    }
  }
}
