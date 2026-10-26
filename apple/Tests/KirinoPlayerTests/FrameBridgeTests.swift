// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Darwin
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DecodedFrame: @unchecked Sendable {
  let pointer: OpaquePointer
  init(_ pointer: OpaquePointer) { self.pointer = pointer }
  deinit { kirino_frame_release(pointer) }
}

final class FrameBridgeTests: XCTestCase, @unchecked Sendable {
  func testCoreSymbolsResolveFromSelectedBuild() {
    let release: @convention(c) (OpaquePointer?) -> Void = kirino_frame_release
    var information = Dl_info()
    inputAssertEqual(dladdr(unsafeBitCast(release, to: UnsafeRawPointer.self), &information), 1)
    guard let filename = information.dli_fname else {
      XCTFail("native symbol has no image")
      return
    }
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let expected =
      ProcessInfo.processInfo.environment["KIRINO_CORE_BUILD"]
      ?? root.appendingPathComponent(".local/build/core").path
    inputAssertEqual(
      URL(fileURLWithPath: String(cString: filename)).deletingLastPathComponent()
        .resolvingSymlinksInPath().path,
      URL(fileURLWithPath: expected).resolvingSymlinksInPath().path
    )
  }
  static func frame(_ fixture: String, kind: KirinoMediaKind, hardware: Bool = false) async throws
    -> DecodedFrame
  {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
    let input = FileInput(url: root.appendingPathComponent(".local/fixtures/\(fixture).ts"))
    _ = try await input.open()
    let native = try NativeInput(input)
    return try await withCheckedThrowingContinuation { continuation in
      DispatchQueue.global().async {
        var source = native.source
        var demux: OpaquePointer?
        let status = kirino_demux_open(&source, nil, &demux)
        guard status == KIRINO_OK, let demux else {
          continuation.resume(throwing: InputFailure.ioError)
          return
        }
        defer { kirino_demux_destroy(demux) }
        var catalog: OpaquePointer?
        _ = kirino_demux_catalog(demux, &catalog)
        guard let catalog else {
          continuation.resume(throwing: InputFailure.ioError)
          return
        }
        defer { kirino_catalog_release(catalog) }
        let view = kirino_catalog_view(catalog)!.pointee
        let tracks = UnsafeBufferPointer(start: view.tracks, count: view.track_count)
        guard var track = tracks.first(where: { $0.kind == kind }) else {
          continuation.resume(throwing: InputFailure.unsupported)
          return
        }
        var configuration = KirinoDecodeConfig()
        configuration.video_path =
          hardware ? KIRINO_DECODE_REQUIRE_HARDWARE : KIRINO_DECODE_SOFTWARE
        var decoder: OpaquePointer?
        guard kirino_decoder_create(&track, &configuration, &decoder) == KIRINO_OK, let decoder
        else {
          continuation.resume(throwing: InputFailure.unsupported)
          return
        }
        defer { kirino_decoder_destroy(decoder) }
        for _ in 0..<1024 {
          var packet: OpaquePointer?
          let status = kirino_demux_next(demux, &packet)
          if status == KIRINO_END {
            _ = kirino_decoder_drain(decoder)
          } else if status == KIRINO_OK, let packet {
            if kirino_packet_view(packet)!.pointee.track_id == track.track_id {
              _ = kirino_decoder_send(decoder, packet)
            }
            kirino_packet_release(packet)
          } else {
            break
          }
          var frame: OpaquePointer?
          if kirino_decoder_receive(decoder, &frame) == KIRINO_OK, let frame {
            continuation.resume(returning: DecodedFrame(frame))
            return
          }
        }
        continuation.resume(throwing: InputFailure.ioError)
      }
    }
  }

  func testSoftwareAndHardwarePixelsOutliveFrameAndDecoder() async throws {
    for hardware in [false, true] {
      var frame: DecodedFrame? = try await Self.frame(
        hardware ? "avc-stereo" : "mpeg2-mono", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      var pixel: Unmanaged<CVPixelBuffer>?
      let result = kirino_apple_copy_pixel_buffer(frame!.pointer, &pixel, nil)
      inputAssertEqual(result, KIRINO_OK)
      guard let pixel else {
        XCTFail("no pixel output")
        continue
      }
      let owned = pixel.takeRetainedValue()
      frame = nil
      inputAssertEqual(CVPixelBufferGetWidth(owned), 320)
      inputAssertEqual(CVPixelBufferGetHeight(owned), 240)
      XCTAssertNotNil(CVPixelBufferGetIOSurface(owned))
      inputAssertEqual(CVPixelBufferLockBaseAddress(owned, .readOnly), kCVReturnSuccess)
      XCTAssertNotNil(CVPixelBufferGetBaseAddressOfPlane(owned, 0))
      CVPixelBufferUnlockBaseAddress(owned, .readOnly)
    }
  }

  func testPCMOutlivesFrameForMonoStereoAndSurround() async throws {
    for (fixture, channels) in [("mpeg2-mono", 1), ("avc-stereo", 2), ("mpeg2-surround", 6)] {
      var frame: DecodedFrame? = try await Self.frame(fixture, kind: KIRINO_MEDIA_AUDIO)
      let view = kirino_frame_view(frame!.pointer)!.pointee
      let samples = view.sample_count
      inputAssertEqual(view.sample_format, KIRINO_SAMPLE_F32)
      let expected = (0..<16).flatMap { index in
        (0..<channels).map { channel in
          let plane = view.planes![view.planar ? channel : 0]
          return plane.data!.withMemoryRebound(to: Float.self, capacity: Int(samples)) {
            $0[view.planar ? index : index * channels + channel]
          }
        }
      }
      var sample: Unmanaged<CMSampleBuffer>?
      inputAssertEqual(kirino_apple_copy_audio_sample(frame!.pointer, &sample, nil), KIRINO_OK)
      guard let sample else {
        XCTFail("no PCM output")
        continue
      }
      let owned = sample.takeRetainedValue()
      frame = nil
      inputAssertEqual(CMSampleBufferGetNumSamples(owned), Int(samples))
      let format = CMSampleBufferGetFormatDescription(owned)!
      let asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format)!.pointee
      inputAssertEqual(Int(asbd.mChannelsPerFrame), channels)
      inputAssertEqual(asbd.mSampleRate, 48000)
      inputAssertEqual(
        CMBlockBufferGetDataLength(CMSampleBufferGetDataBuffer(owned)!), Int(samples) * channels * 4
      )
      var actual = [Float](repeating: 0, count: expected.count)
      let copied = actual.withUnsafeMutableBytes {
        CMBlockBufferCopyDataBytes(
          CMSampleBufferGetDataBuffer(owned)!, atOffset: 0, dataLength: $0.count,
          destination: $0.baseAddress!)
      }
      inputAssertEqual(copied, noErr)
      inputAssertEqual(actual, expected)
    }
  }

  func testFullRangeStorageAndUnknownColourAttachments() async throws {
    for hardware in [false, true] {
      let decoded = try await Self.frame(
        "p3-full-range", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let view = kirino_frame_view(decoded.pointer)!.pointee
      inputAssertEqual(view.colour_range, KIRINO_RANGE_FULL)
      var pixel: Unmanaged<CVPixelBuffer>?
      inputAssertEqual(kirino_apple_copy_pixel_buffer(decoded.pointer, &pixel, nil), KIRINO_OK)
      let owned = try XCTUnwrap(pixel?.takeRetainedValue())
      inputAssertEqual(
        CVPixelBufferGetPixelFormatType(owned), kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
      if view.colour_primaries < 0 {
        XCTAssertNil(CVBufferCopyAttachment(owned, kCVImageBufferColorPrimariesKey, nil))
      }
      if view.colour_transfer < 0 {
        XCTAssertNil(CVBufferCopyAttachment(owned, kCVImageBufferTransferFunctionKey, nil))
      }
      if view.colour_matrix < 0 {
        XCTAssertNil(CVBufferCopyAttachment(owned, kCVImageBufferYCbCrMatrixKey, nil))
      }
      if view.sar_num > 0 {
        let sar =
          CVBufferCopyAttachment(owned, kCVImageBufferPixelAspectRatioKey, nil) as? [String: Int]
        inputAssertEqual(
          sar?[kCVImageBufferPixelAspectRatioHorizontalSpacingKey as String], Int(view.sar_num))
        inputAssertEqual(
          sar?[kCVImageBufferPixelAspectRatioVerticalSpacingKey as String], Int(view.sar_den))
      }
    }
  }

  func testImageCopyUsesImmutableSampleColourInsteadOfChangedPixelAttachments() throws {
    let sample = try ImageSamples.video()
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(sample))
    let unspecified = "ColorPrimaries#2" as CFString
    CVBufferSetAttachment(pixel, kCVImageBufferColorPrimariesKey, unspecified, .shouldPropagate)
    CVBufferSetAttachment(
      pixel, "org.libkirino.video-format" as CFString,
      ["primaries": 1, "transfer": 1, "matrix": 1, "range": 1] as CFDictionary, .shouldPropagate)
    var copied: Unmanaged<CMSampleBuffer>?
    var bytes = 0
    XCTAssertEqual(kirino_apple_copy_video_sample(sample, 65536, &copied, &bytes), KIRINO_OK)
    let image = try XCTUnwrap(
      CMSampleBufferGetImageBuffer(try XCTUnwrap(copied?.takeRetainedValue())))
    let (metadata, _, _) = try ImageVideoMetadata.read(image)
    XCTAssertEqual(metadata.colorPrimaries, 1)
    XCTAssertEqual(metadata.transferCharacteristics, 1)
    XCTAssertEqual(metadata.matrixCoefficients, 1)
    XCTAssertEqual(
      CVBufferCopyAttachment(pixel, kCVImageBufferColorPrimariesKey, nil) as? String,
      unspecified as String)
  }

  func testKnownSDRColourAndNonSquarePixels() async throws {
    for hardware in [false, true] {
      let decoded = try await Self.frame("p3-colour", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let view = kirino_frame_view(decoded.pointer)!.pointee
      inputAssertEqual(view.colour_primaries, 1)
      inputAssertEqual(view.colour_transfer, 1)
      inputAssertEqual(view.colour_matrix, 1)
      inputAssertEqual(view.sar_num, 4)
      inputAssertEqual(view.sar_den, 3)
      var output: Unmanaged<CVPixelBuffer>?
      inputAssertEqual(kirino_apple_copy_pixel_buffer(decoded.pointer, &output, nil), KIRINO_OK)
      let pixel = try XCTUnwrap(output?.takeRetainedValue())
      inputAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferColorPrimariesKey, nil) as? String,
        kCVImageBufferColorPrimaries_ITU_R_709_2 as String)
      let original =
        CVBufferCopyAttachment(pixel, "org.libkirino.video-format" as CFString, nil)
        as? [String: NSNumber]
      inputAssertEqual(original?["primaries"]?.int32Value, view.colour_primaries)
      inputAssertEqual(original?["transfer"]?.int32Value, view.colour_transfer)
      inputAssertEqual(original?["matrix"]?.int32Value, view.colour_matrix)
      inputAssertEqual(original?["range"]?.uint32Value, view.colour_range.rawValue)
      inputAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
        kCVImageBufferTransferFunction_ITU_R_709_2 as String)
      inputAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil) as? String,
        kCVImageBufferYCbCrMatrix_ITU_R_709_2 as String)
      let sar =
        CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil) as? [String: Int]
      inputAssertEqual(sar?[kCVImageBufferPixelAspectRatioHorizontalSpacingKey as String], 4)
      inputAssertEqual(sar?[kCVImageBufferPixelAspectRatioVerticalSpacingKey as String], 3)
    }
  }
}
