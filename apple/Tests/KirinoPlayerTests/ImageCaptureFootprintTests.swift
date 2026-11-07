// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Darwin
import XCTest

@testable import KirinoPlayer

/// Compares the physical-footprint growth of one capture with what the job reserved.
/// Run it in its own process: earlier tests leave caches that hide growth.
final class ImageCaptureFootprintTests: XCTestCase, @unchecked Sendable {
  private static func footprint() -> Int {
    var info = task_vm_info_data_t()
    var count = mach_msg_type_number_t(
      MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
    let status = withUnsafeMutablePointer(to: &info) {
      $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
        task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
      }
    }
    return status == KERN_SUCCESS ? Int(info.phys_footprint) : 0
  }
  private final class Sampler: @unchecked Sendable {
    private let lock = NSLock()
    private var running = true
    private var peak = 0
    private let done = DispatchSemaphore(value: 0)
    init() {
      Thread.detachNewThread { [self] in
        while lock.withLock({ running }) {
          let value = ImageCaptureFootprintTests.footprint()
          lock.withLock { peak = max(peak, value) }
          usleep(500)
        }
        done.signal()
      }
    }
    func stop() -> Int {
      lock.withLock { running = false }
      done.wait()
      return lock.withLock { peak }
    }
  }
  private func source(
    width: Int, height: Int, hlg: Bool, budget: PresentationBudget
  ) throws -> DisplayImageSource {
    let pixel = try XCTUnwrap(
      CMSampleBufferGetImageBuffer(
        ImageSamples.video(
          width: width, height: height,
          pixelFormat: hlg
            ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)))
    if hlg {
      CVPixelBufferLockBaseAddress(pixel, [])
      for (plane, value) in [(0, UInt16(600)), (1, 512)] {
        let base = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(pixel, plane))
        base.assumingMemoryBound(to: UInt16.self).update(
          repeating: value << 6,
          count: CVPixelBufferGetBytesPerRowOfPlane(pixel, plane)
            * CVPixelBufferGetHeightOfPlane(pixel, plane) / 2)
      }
      CVPixelBufferUnlockBaseAddress(pixel, [])
      for (key, value) in [
        (kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020),
        (kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_2100_HLG),
        (kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020),
      ] {
        CVBufferSetAttachment(pixel, key, value, .shouldPropagate)
      }
    }
    var description: CMVideoFormatDescription?
    CMVideoFormatDescriptionCreateForImageBuffer(
      allocator: nil, imageBuffer: pixel, formatDescriptionOut: &description)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 30), presentationTimeStamp: .zero,
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    CMSampleBufferCreateReadyWithImageBuffer(
      allocator: nil, imageBuffer: pixel, formatDescription: try XCTUnwrap(description),
      sampleTiming: &timing, sampleBufferOut: &sample)
    let id = PlaybackSourceID(value: 1)
    return try ImageCapture.copy(
      ObservedVideo(
        pixelBuffer: pixel, sample: try XCTUnwrap(sample),
        identity: PresentationIdentity(
          scope: PresentationScope(sourceID: id, generation: 1, epoch: 0),
          nativeEpoch: 0,
          sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0),
          trackID: PlaybackTrackID(sourceID: id, value: 1), pts: .invalid,
          duration: .invalid),
        output: .normal, stamp: VideoObservationStamp(revision: 1, uptimeNanoseconds: 1)),
      captions: nil, budget: budget)
  }

  private static let cases:
    [String: (hlg: Bool, range: ImageDynamicRange, encoding: ImageEncoding)] = [
      "hlg-heif": (true, .source, .heif(quality: 0.8)),
      "hlg-sdr-png": (true, .sdr, .png),
      "hlg-sdr-jpeg": (true, .sdr, .jpeg(quality: 0.8)),
      "hlg-sdr-heif": (true, .sdr, .heif(quality: 0.8)),
      "sdr-png": (false, .sdr, .png),
      "sdr-jpeg": (false, .sdr, .jpeg(quality: 0.8)),
      "sdr-heif": (false, .sdr, .heif(quality: 0.8)),
    ]

  /// Each case runs in a fresh child process, because freed memory that the
  /// allocator keeps would hide the growth of later cases in one process.
  func testEachCaptureFootprintStaysWithinItsReservation() throws {
    let environment = ProcessInfo.processInfo.environment
    if let name = environment["KIRINO_FOOTPRINT_CASE"],
      let size = environment["KIRINO_FOOTPRINT_SIZE"]?.split(separator: "x").compactMap({ Int($0) }
      ),
      size.count == 2
    {
      try measure(name, width: size[0], height: size[1])
      return
    }
    let bundle = Bundle(for: Self.self).bundleURL
    for size in ["3840x2160", "7680x4320"] {
      for name in Self.cases.keys.sorted() {
        let child = Process()
        child.executableURL = URL(fileURLWithPath: "/usr/bin/xcrun")
        child.arguments = [
          "xctest", "-XCTest",
          "KirinoPlayerTests.ImageCaptureFootprintTests/testEachCaptureFootprintStaysWithinItsReservation",
          bundle.path,
        ]
        child.environment = environment.merging(
          ["KIRINO_FOOTPRINT_CASE": name, "KIRINO_FOOTPRINT_SIZE": size]) { $1 }
        let output = Pipe()
        child.standardOutput = output
        child.standardError = output
        try child.run()
        let text = String(
          decoding: output.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        child.waitUntilExit()
        let line = text.split(separator: "\n").first { $0.hasPrefix("FOOTPRINT") }
        print(line ?? "FOOTPRINT \(size) \(name): no measurement")
        XCTAssertNotNil(line, "\(size) \(name) measured")
        XCTAssertEqual(child.terminationStatus, 0, "\(size) \(name)")
      }
    }
  }

  private func measure(_ name: String, width: Int, height: Int) throws {
    let chosen = try XCTUnwrap(Self.cases[name])
    _ = try ImageCapture.render(
      source(width: 64, height: 48, hlg: chosen.hlg, budget: PresentationBudget()),
      dynamicRange: chosen.range, encoding: chosen.encoding)
    let budget = PresentationBudget()
    let value = try source(width: width, height: height, hlg: chosen.hlg, budget: budget)
    let copy = budget.usage.bytes
    let before = Self.footprint()
    let sampler = Sampler()
    let captured = try ImageCapture.render(
      value, dynamicRange: chosen.range, encoding: chosen.encoding)
    let growth = sampler.stop() - before
    let reserved = budget.usage.peakBytes - copy
    print(
      "FOOTPRINT \(width)x\(height) \(name): peak growth \(growth >> 20) MiB,"
        + " reserved beyond the copy \(reserved >> 20) MiB")
    XCTAssertLessThanOrEqual(growth, reserved, "\(width)x\(height) \(name)")
    withExtendedLifetime(captured) {}
  }
}
