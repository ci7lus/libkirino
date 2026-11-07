// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private struct YUVBenchmarkField: Sendable {
  let frame: FrozenCoverFrame
  let identity: PresentationIdentity
}
private enum YUVBenchmarkFailure: Error {
  case invalidInput, missingExecution, unchangedOutput, deadlineExceeded
}
private struct YUVBenchmarkRun: Encodable {
  let completed: Int
  let gpuP95Milliseconds, composeP95Milliseconds: Double
}
private struct YUVBenchmarkReport: Encodable {
  let schema = 1
  let os = ProcessInfo.processInfo.operatingSystemVersionString
  let cpuCount = ProcessInfo.processInfo.processorCount
  var status = "running"
  var failure: String?
  var profiled = false
  var runs: [YUVBenchmarkRun] = []
  var textures: [YUVTextureDescription] = []
  var outputBytes = 0, gpuBytes = 0
  var sourceFields = 0
}

final class YUVCompositorBenchmarkTests: XCTestCase, @unchecked Sendable {
  private var root: URL {
    URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
  }
  private func fields() async throws -> [YUVBenchmarkField] {
    let driver = FileInput(url: root.appendingPathComponent(".local/fixtures/group3-1080i.ts"))
    _ = try await driver.open()
    return try await withCheckedThrowingContinuation { completion in
      DispatchQueue.global().async {
        do {
          let input = try NativeInput(driver)
          var source = input.source
          var worker: OpaquePointer?
          guard openTestMediaWorker(&source, nil, &worker) == KIRINO_OK, let worker
          else {
            throw InputFailure.ioError
          }
          defer {
            kirino_apple_worker_destroy(worker)
            withExtendedLifetime(input) {}
          }
          var result: [YUVBenchmarkField] = []
          for _ in 0..<10000 {
            var media: OpaquePointer?
            let status = receiveNextNativeMedia(worker, &media)
            if let media {
              defer { kirino_apple_media_release(media) }
              let view = try XCTUnwrap(kirino_apple_media_view(media)).pointee
              if view.kind == KIRINO_MEDIA_VIDEO {
                let sample = try XCTUnwrap(kirino_apple_media_sample(media))
                let track = PlaybackTrackID(view.track_id)
                result.append(
                  YUVBenchmarkField(
                    frame: FrozenCoverFrame(sample: sample),
                    identity: PresentationIdentity(
                      scope: PresentationScope(
                        sourceID: track.sourceID,
                        generation: 0, epoch: 0), nativeEpoch: view.epoch,
                      sampleID: VideoSampleIdentity(
                        serial: view.video_sample_serial,
                        decodedFrameSerial: view.video_frame_serial,
                        outputIndex: view.video_output_index),
                      trackID: track,
                      pts: PlaybackTime(
                        CMSampleBufferGetPresentationTimeStamp(sample),
                        epoch: 0),
                      duration: PlaybackTime(
                        CMSampleBufferGetDuration(sample), epoch: 0))))
              }
            }
            if result.count == 8 { break }
            if status == KIRINO_END { break }
            guard status == KIRINO_OK || status == KIRINO_AGAIN else {
              throw InputFailure.ioError
            }
          }
          guard result.count == 8 else { throw InputFailure.ioError }
          completion.resume(returning: result)
        } catch { completion.resume(throwing: error) }
      }
    }
  }
  private func p95(_ values: [Double]) -> Double {
    values.sorted()[Int(ceil(Double(values.count) * 0.95)) - 1]
  }
  private func saveVisual(_ result: CompositedVideo, to url: URL) throws {
    let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
    let observed = ObservedVideo(
      pixelBuffer: pixel, sample: result.sample,
      identity: result.identity, output: .pictureInPicture,
      stamp: VideoObservationStamp(
        revision: 1, uptimeNanoseconds: DispatchTime.now().uptimeNanoseconds))
    let owned = try ImageCapture.copy(observed, captions: nil, budget: PresentationBudget())
    let image = try ImageCapture.render(owned, request: .init(sdrVideo: .png))
    try XCTUnwrap(image.encodedData).write(to: url)
  }
  private func changed(source: CMSampleBuffer, destination: CMSampleBuffer) throws -> Bool {
    let a = try XCTUnwrap(CMSampleBufferGetImageBuffer(source))
    let b = try XCTUnwrap(CMSampleBufferGetImageBuffer(destination))
    CVPixelBufferLockBaseAddress(a, .readOnly)
    CVPixelBufferLockBaseAddress(b, .readOnly)
    defer {
      CVPixelBufferUnlockBaseAddress(a, .readOnly)
      CVPixelBufferUnlockBaseAddress(b, .readOnly)
    }
    let aBase = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(a, 0))
    let bBase = try XCTUnwrap(CVPixelBufferGetBaseAddressOfPlane(b, 0))
    for y in 0..<CVPixelBufferGetHeight(a) {
      if memcmp(
        aBase.advanced(by: y * CVPixelBufferGetBytesPerRowOfPlane(a, 0)),
        bBase.advanced(by: y * CVPixelBufferGetBytesPerRowOfPlane(b, 0)),
        CVPixelBufferGetWidth(a)) != 0
      {
        return true
      }
    }
    return false
  }
  func test1080iFieldGPUDeadlineAndVisualArtifacts() async throws {
    let directory = root.appendingPathComponent(".local/reports/group3")
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    var report = YUVBenchmarkReport()
    report.profiled = ProcessInfo.processInfo.environment["KIRINO_YUV_PROFILE"] == "1"
    let reportURL = directory.appendingPathComponent(
      report.profiled ? "yuv-profiled.json" : "yuv-gate.json")
    func save() throws {
      let encoder = JSONEncoder()
      encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
      try encoder.encode(report).write(to: reportURL, options: .atomic)
    }
    try save()
    do {
      let source = try await fields()
      report.sourceFields = source.count
      guard
        source.compactMap({ $0.identity.sampleID?.outputIndex }) == [
          1, 2, 1, 2, 1, 2, 1, 2,
        ]
      else {
        throw YUVBenchmarkFailure.invalidInput
      }
      for field in source {
        guard
          CMTimeCompare(
            CMSampleBufferGetDuration(field.frame.sample),
            CMTime(value: 1001, timescale: 60000)) == 0
        else {
          throw YUVBenchmarkFailure.invalidInput
        }
      }
      let caption = try await CaptionInformationTests.result(width: 1920, height: 1080)
      let superimpose = try await CaptionInformationTests.result(
        plane: .superimpose, width: 1920, height: 1080)
      let receipt = AppliedCaptionSnapshot(
        scope: caption.key.scope, sequence: 1,
        results: [caption, superimpose], position: caption.position)
      XCTAssertFalse(try XCTUnwrap(receipt.image).regions.isEmpty)
      let compositor = try await YUVCaptionCompositor.make()
      for field in source {
        _ = try await compositor.compose(
          sample: field.frame.sample, identity: field.identity, captions: receipt)
      }
      var profiler: Process?
      if report.profiled {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/sample")
        process.arguments = [
          String(ProcessInfo.processInfo.processIdentifier), "1", "-file",
          directory.appendingPathComponent("yuv-profile.txt").path,
        ]
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        try process.run()
        profiler = process
      }
      defer { profiler?.waitUntilExit() }
      let iterations = report.profiled ? 600 : 60
      for _ in 0..<5 {
        var gpu: [Double] = []
        var wall: [Double] = []
        for index in 0..<iterations {
          let field = source[index % source.count]
          let begin = DispatchTime.now().uptimeNanoseconds
          let result = try await compositor.compose(
            sample: field.frame.sample, identity: field.identity, captions: receipt)
          wall.append(Double(DispatchTime.now().uptimeNanoseconds - begin) / 1_000_000)
          gpu.append(try XCTUnwrap(result.gpuSeconds) * 1000)
          guard gpu.last! > 0 else { throw YUVBenchmarkFailure.missingExecution }
          let pixel = try XCTUnwrap(CMSampleBufferGetImageBuffer(result.sample))
          XCTAssertEqual(CVPixelBufferGetWidth(pixel), 1920)
          XCTAssertEqual(CVPixelBufferGetHeight(pixel), 1080)
          XCTAssertEqual(
            CVPixelBufferGetPixelFormatType(pixel),
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
          if index == 0 {
            report.textures = result.textures
            guard try changed(source: field.frame.sample, destination: result.sample)
            else {
              throw YUVBenchmarkFailure.unchangedOutput
            }
          }
        }
        report.runs.append(
          YUVBenchmarkRun(
            completed: gpu.count,
            gpuP95Milliseconds: p95(gpu), composeP95Milliseconds: p95(wall)))
        try save()
      }
      let hd = try await compositor.compose(
        sample: source[0].frame.sample,
        identity: source[0].identity, captions: receipt)
      try saveVisual(hd, to: directory.appendingPathComponent("yuv-caption-hd.png"))
      let sdCaption = try await CaptionInformationTests.result(width: 720, height: 480)
      let sdReceipt = AppliedCaptionSnapshot(
        scope: sdCaption.key.scope, sequence: 1,
        results: [sdCaption], position: sdCaption.position)
      let sdSample = try ImageSamples.video(width: 720, height: 480)
      CVBufferSetAttachment(
        CMSampleBufferGetImageBuffer(sdSample)!, kCVImageBufferChromaLocationTopFieldKey,
        kCVImageBufferChromaLocation_Left, .shouldPropagate)
      CVBufferSetAttachment(
        CMSampleBufferGetImageBuffer(sdSample)!, kCVImageBufferPixelAspectRatioKey,
        [
          kCVImageBufferPixelAspectRatioHorizontalSpacingKey: 8,
          kCVImageBufferPixelAspectRatioVerticalSpacingKey: 9,
        ] as CFDictionary, .shouldPropagate)
      let sdIdentity = PresentationIdentity(
        scope: source[0].identity.scope, nativeEpoch: 0,
        sampleID: source[0].identity.sampleID, trackID: source[0].identity.trackID,
        pts: PlaybackTime(CMSampleBufferGetPresentationTimeStamp(sdSample), epoch: 0),
        duration: PlaybackTime(CMSampleBufferGetDuration(sdSample), epoch: 0))
      let sd = try await compositor.compose(
        sample: sdSample, identity: sdIdentity, captions: sdReceipt)
      try saveVisual(sd, to: directory.appendingPathComponent("yuv-caption-sd.png"))
      report.outputBytes = compositor.outputUsage.peakBytes
      report.gpuBytes = compositor.gpuUsage.peakBytes
      guard
        report.runs.allSatisfy({
          $0.completed == iterations && $0.gpuP95Milliseconds <= 16.7
        })
      else {
        throw YUVBenchmarkFailure.deadlineExceeded
      }
      report.status = "completed"
      try save()
    } catch {
      report.status = "failed"
      report.failure = String(describing: error)
      try save()
      throw error
    }
  }
}
