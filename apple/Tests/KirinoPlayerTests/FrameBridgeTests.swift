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
  static func frame(
    _ fixture: String, kind: KirinoMediaKind, hardware: Bool = false,
    frameIndex: Int = 0
  ) async throws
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
        guard kirino_decoder_create(&track, &configuration, &decoder, nil) == KIRINO_OK, let decoder
        else {
          continuation.resume(throwing: InputFailure.unsupported)
          return
        }
        defer { kirino_decoder_destroy(decoder) }
        var received = 0
        for _ in 0..<1024 {
          var packet: OpaquePointer?
          let status = kirino_demux_next(demux, &packet)
          if status == KIRINO_END {
            _ = kirino_decoder_drain(decoder)
          } else if status == KIRINO_OK, let packet {
            if kirino_packet_view(packet)!.pointee.track.value == track.id.value
              && kirino_packet_view(packet)!.pointee.track.source.value == track.id.source.value
            {
              _ = kirino_decoder_send(decoder, packet)
            }
            kirino_packet_release(packet)
          } else {
            break
          }
          var frame: OpaquePointer?
          if kirino_decoder_receive(decoder, &frame) == KIRINO_OK, let frame {
            if received < frameIndex {
              received += 1
              kirino_frame_release(frame)
              continue
            }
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
      let converter = try VideoFrameConverter()
      var frame: DecodedFrame? = try await Self.frame(
        hardware ? "avc-stereo" : "mpeg2-mono", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let owned = try converter.copy(frame!.pointer)
      frame = nil
      converter.destroy()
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
      let expected = (0..<Int(samples)).flatMap { index in
        (0..<channels).map { channel in
          let plane = view.planes![view.planar ? channel : 0]
          return plane.data!.withMemoryRebound(
            to: Float.self, capacity: view.planar ? Int(samples) : Int(samples) * channels
          ) {
            $0[view.planar ? index : index * channels + channel].bitPattern
          }
        }
      }
      var sample: Unmanaged<CMSampleBuffer>?
      inputAssertEqual(
        kirino_apple_copy_audio_sample(frame!.pointer, KIRINO_APPLE_AUDIO_DIRECT, &sample, nil),
        KIRINO_OK)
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
      var actual = [UInt32](repeating: 0, count: expected.count)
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
    let converter = try VideoFrameConverter()
    for hardware in [false, true] {
      let decoded = try await Self.frame(
        "p3-full-range", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let view = kirino_frame_view(decoded.pointer)!.pointee
      inputAssertEqual(view.colour_range, KIRINO_RANGE_FULL)
      let owned = try converter.copy(decoded.pointer)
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
    XCTAssertEqual(kirino_apple_copy_video_sample(sample, nil, 65536, &copied, &bytes), KIRINO_OK)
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

  func testBT2020TransferIsAttachedAsTheBT709Function() async throws {
    let converter = try VideoFrameConverter()
    for hardware in [false, true] {
      let decoded = try await Self.frame(
        "p3-bt2020-sdr", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let view = kirino_frame_view(decoded.pointer)!.pointee
      inputAssertEqual(view.colour_transfer, 14)
      let pixel = try converter.copy(decoded.pointer)
      inputAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil) as? String,
        kCVImageBufferTransferFunction_ITU_R_709_2 as String)
      inputAssertEqual(
        CVBufferCopyAttachment(pixel, kCVImageBufferColorPrimariesKey, nil) as? String,
        kCVImageBufferColorPrimaries_ITU_R_2020 as String)
      let original =
        CVBufferCopyAttachment(pixel, "org.libkirino.video-format" as CFString, nil)
        as? [String: NSNumber]
      inputAssertEqual(original?["transfer"]?.int32Value, 14)
      XCTAssertNoThrow(try ImageVideoMetadata.read(pixel))
    }
  }

  func testKnownSDRColourAndNonSquarePixels() async throws {
    let converter = try VideoFrameConverter()
    for hardware in [false, true] {
      let decoded = try await Self.frame("p3-colour", kind: KIRINO_MEDIA_VIDEO, hardware: hardware)
      let view = kirino_frame_view(decoded.pointer)!.pointee
      inputAssertEqual(view.colour_primaries, 1)
      inputAssertEqual(view.colour_transfer, 1)
      inputAssertEqual(view.colour_matrix, 1)
      inputAssertEqual(view.sar_num, 4)
      inputAssertEqual(view.sar_den, 3)
      let pixel = try converter.copy(decoded.pointer)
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

  private static func visibleBytes(_ pixel: CVPixelBuffer) throws -> Data {
    XCTAssertEqual(CVPixelBufferLockBaseAddress(pixel, .readOnly), kCVReturnSuccess)
    defer { CVPixelBufferUnlockBaseAddress(pixel, .readOnly) }
    var bytes = Data()
    for plane in 0..<2 {
      let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
      let width = CVPixelBufferGetWidthOfPlane(pixel, plane) * (plane == 0 ? 1 : 2)
      let stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
      for row in 0..<CVPixelBufferGetHeightOfPlane(pixel, plane) {
        bytes.append(
          base.advanced(by: row * stride).assumingMemoryBound(to: UInt8.self), count: width)
      }
    }
    return bytes
  }

  private static func decodedNV12Bytes(_ frame: DecodedFrame) throws -> Data {
    let view = try XCTUnwrap(kirino_frame_view(frame.pointer)).pointee
    XCTAssertEqual(view.pixel_format, KIRINO_PIXEL_YUV420P)
    XCTAssertEqual(view.plane_count, 3)
    let planes = try XCTUnwrap(view.planes)
    let width = Int(view.width)
    let height = Int(view.height)
    var bytes = Data()
    let luma = try XCTUnwrap(planes[0].data)
    for row in 0..<height {
      bytes.append(luma.advanced(by: row * Int(planes[0].stride)), count: width)
    }
    let u = try XCTUnwrap(planes[1].data)
    let v = try XCTUnwrap(planes[2].data)
    for row in 0..<((height + 1) / 2) {
      for column in 0..<((width + 1) / 2) {
        bytes.append(u[row * Int(planes[1].stride) + column])
        bytes.append(v[row * Int(planes[2].stride) + column])
      }
    }
    return bytes
  }

  func testRetainedSoftwareOutputsSurvivePoolExhaustionAndFormatChanges() async throws {
    let converter = try VideoFrameConverter()
    let video = try await Self.frame("mpeg2-mono", kind: KIRINO_MEDIA_VIDEO)
    let laterVideo = try await Self.frame("mpeg2-mono", kind: KIRINO_MEDIA_VIDEO, frameIndex: 3)
    let full = try await Self.frame("p3-full-range", kind: KIRINO_MEDIA_VIDEO)
    let large = try await Self.frame("group2-base", kind: KIRINO_MEDIA_VIDEO)
    let frames = [video, full, large]
    let expected = try frames.map(Self.decodedNV12Bytes)
    let laterExpected = try Self.decodedNV12Bytes(laterVideo)
    XCTAssertNotEqual(expected[0], laterExpected)
    var held: [(CVPixelBuffer, Data)] = []
    for index in 0..<6 {
      let pixel = try converter.copy(index % 2 == 0 ? video.pointer : laterVideo.pointer)
      let bytes = index % 2 == 0 ? expected[0] : laterExpected
      XCTAssertEqual(try Self.visibleBytes(pixel), bytes)
      held.append((pixel, bytes))
    }
    for index in [1, 2, 0, 2, 1, 0] {
      let pixel = try converter.copy(frames[index].pointer)
      let view = kirino_frame_view(frames[index].pointer)!.pointee
      XCTAssertEqual(CVPixelBufferGetWidth(pixel), Int(view.width))
      XCTAssertEqual(CVPixelBufferGetHeight(pixel), Int(view.height))
      XCTAssertEqual(
        CVPixelBufferGetPixelFormatType(pixel),
        view.colour_range == KIRINO_RANGE_FULL
          ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
      XCTAssertEqual(try Self.visibleBytes(pixel), expected[index])
      held.append((pixel, expected[index]))
    }
    converter.reset()
    converter.reset()
    XCTAssertEqual(try Self.visibleBytes(converter.copy(video.pointer)), expected[0])
    converter.destroy()
    for (pixel, bytes) in held {
      XCTAssertEqual(try Self.visibleBytes(pixel), bytes)
    }
  }

  func testSoftwareCheckoutsRefreshMetadataAndRemoveConsumerAttachments() async throws {
    let converter = try VideoFrameConverter()
    let known = try await Self.frame("p3-colour", kind: KIRINO_MEDIA_VIDEO)
    let unspecified = try await Self.frame("p3-full-range", kind: KIRINO_MEDIA_VIDEO)
    let frames = [known, unspecified]
    let expected = try frames.map(Self.decodedNV12Bytes)
    for index in 0..<16 {
      try autoreleasepool {
        let selected = (index / 2) % 2
        let frame = frames[selected]
        let view = kirino_frame_view(frame.pointer)!.pointee
        let pixel = try converter.copy(frame.pointer)
        XCTAssertEqual(try Self.visibleBytes(pixel), expected[selected])
        for key in [
          "org.libkirino.test.consumer", "org.libkirino.presentation",
          "org.libkirino.apple.native-frame",
        ] {
          XCTAssertNil(CVBufferCopyAttachment(pixel, key as CFString, nil))
        }
        let format =
          CVBufferCopyAttachment(pixel, "org.libkirino.video-format" as CFString, nil)
          as? [String: NSNumber]
        XCTAssertEqual(format?["matrix"]?.int32Value, view.colour_matrix)
        XCTAssertEqual(format?["primaries"]?.int32Value, view.colour_primaries)
        XCTAssertEqual(format?["transfer"]?.int32Value, view.colour_transfer)
        XCTAssertEqual(format?["range"]?.uint32Value, view.colour_range.rawValue)
        let sar =
          CVBufferCopyAttachment(pixel, kCVImageBufferPixelAspectRatioKey, nil)
          as? [String: Int]
        XCTAssertEqual(
          sar?[kCVImageBufferPixelAspectRatioHorizontalSpacingKey as String], Int(view.sar_num))
        XCTAssertEqual(
          sar?[kCVImageBufferPixelAspectRatioVerticalSpacingKey as String], Int(view.sar_den))
        XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferFieldCountKey, nil))
        XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferFieldDetailKey, nil))
        if selected == 0 {
          XCTAssertEqual(
            CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil) as? String,
            kCVImageBufferYCbCrMatrix_ITU_R_709_2 as String)
        } else {
          XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, nil))
          XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferColorPrimariesKey, nil))
          XCTAssertNil(CVBufferCopyAttachment(pixel, kCVImageBufferTransferFunctionKey, nil))
        }
        for key in [
          "org.libkirino.test.consumer", "org.libkirino.presentation",
          "org.libkirino.apple.native-frame",
        ] {
          CVBufferSetAttachment(pixel, key as CFString, "stale" as CFString, .shouldPropagate)
        }
        CVBufferSetAttachment(
          pixel, kCVImageBufferFieldCountKey, NSNumber(value: 2), .shouldPropagate)
        CVBufferSetAttachment(
          pixel, kCVImageBufferFieldDetailKey,
          kCVImageBufferFieldDetailTemporalBottomFirst, .shouldPropagate)
      }
    }
  }

  func testConvertersHaveIndependentLifetimesAcrossSoftwareAndHardware() async throws {
    let first = try VideoFrameConverter()
    let second = try VideoFrameConverter()
    let software = try await Self.frame("mpeg2-mono", kind: KIRINO_MEDIA_VIDEO)
    let hardware = try await Self.frame("avc-stereo", kind: KIRINO_MEDIA_VIDEO, hardware: true)
    let expected = try Self.decodedNV12Bytes(software)
    let firstPixel = try first.copy(software.pointer)
    let secondPixel = try second.copy(software.pointer)
    let hardwarePixel = try first.copy(hardware.pointer)
    XCTAssertFalse(CFGetAllocator(hardwarePixel) === kCFAllocatorSystemDefault)
    let hardwareBytes = try Self.visibleBytes(hardwarePixel)
    CVBufferRemoveAllAttachments(hardwarePixel)
    XCTAssertEqual(try Self.visibleBytes(hardwarePixel), hardwareBytes)
    let nextSoftware = try first.copy(software.pointer)
    XCTAssertEqual(try Self.visibleBytes(nextSoftware), expected)
    first.reset()
    first.destroy()
    XCTAssertEqual(try Self.visibleBytes(firstPixel), expected)
    XCTAssertEqual(try Self.visibleBytes(hardwarePixel), hardwareBytes)
    XCTAssertEqual(try Self.visibleBytes(secondPixel), expected)
    XCTAssertEqual(try Self.visibleBytes(second.copy(software.pointer)), expected)
    second.destroy()
    XCTAssertEqual(try Self.visibleBytes(secondPixel), expected)
  }
}
