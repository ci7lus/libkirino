import AVFoundation
// SPDX-License-Identifier: MPL-2.0
import AppKit
import CoreMedia
import CoreVideo
import Foundation
import KirinoPlayer

private struct MinimumVideoHeightReport: Encodable {
  let scenario = "minimum-video-height"
  let pid = ProcessInfo.processInfo.processIdentifier
  var status = "incomplete"
  var minimumVideoHeight: Int?
  var windowID = 0
  var windowVisible = false
  var windowOccluded = false
  var sourceDimensions: [Int]?
  var videoDimensions: [Int]?
  var captionCanvases: [[Int]] = []
  var capturedDimensions: [Int]?
  var videoFrames = 0, audioSamples = 0, clockAdvances = 0
  var rendererRate: Float = 0
  var rendererStatus = "unknown"
  var rendererReady = false
  var peakPendingBytes = 0, peakRetainedOutputBytes = 0
  var captureFailure: String?
  var failure: String?
}

@MainActor func runMinimumVideoHeightProbe(options: Options, show: (PlaybackSession) -> NSWindow)
  async -> Bool
{
  var report = MinimumVideoHeightReport()
  report.minimumVideoHeight = options.minimumVideoHeight
  let session = await PlaybackSession()
  let deadline = ContinuousClock.now + .seconds(options.duration)
  var passed = false
  do {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    try await session.setMinimumVideoHeight(options.minimumVideoHeight)
    let service = options.serviceID.map { PlaybackServiceSelector.ts(serviceID: $0) } ?? .automatic
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(options.fixture)), service: service)
    await session.setMuted(!options.audible)
    await session.setCaptionsVisible(true)
    let window = show(session)
    report.windowID = window.windowNumber
    print("minimum-height-window pid=\(report.pid) window=\(report.windowID)")
    try await session.play()
    var previous: Double?
    repeat {
      try await Task.sleep(for: .milliseconds(50))
      let observation = await session.observation()
      let seconds =
        observation.position.valid && observation.position.timescale > 0
        ? Double(observation.position.value) / Double(observation.position.timescale) : .nan
      if seconds.isFinite {
        if let previous, seconds > previous + 0.01 { report.clockAdvances += 1 }
        previous = seconds
      }
      report.videoFrames = max(report.videoFrames, observation.videoFrames)
      report.audioSamples = max(report.audioSamples, observation.audioSamples)
      report.peakPendingBytes = max(report.peakPendingBytes, observation.peakPendingBytes)
      report.peakRetainedOutputBytes = max(
        report.peakRetainedOutputBytes, observation.peakRetainedOutputBytes)
      if let size = await session.captionInformation().image?.size {
        let canvas = [Int(size.width), Int(size.height)]
        if !report.captionCanvases.contains(canvas) { report.captionCanvases.append(canvas) }
      }
      if observation.state == .ended || observation.state == .failed { break }
    } while .now < deadline
    await session.pause()
    for _ in 0..<20 {
      if await session.observation().rendererRate == 0 { break }
      try await Task.sleep(for: .milliseconds(10))
    }
    let observation = await session.observation()
    report.rendererRate = observation.rendererRate
    report.windowVisible = window.isVisible
    report.windowOccluded = !window.occlusionState.contains(.visible)
    if let renderer = session.displayLayer?.sampleBufferRenderer {
      report.rendererStatus = String(describing: renderer.status)
      report.rendererReady = renderer.isReadyForMoreMediaData
      if let pixel = renderer.displayedPixelBuffer() {
        report.videoDimensions = [CVPixelBufferGetWidth(pixel), CVPixelBufferGetHeight(pixel)]
      }
    }
    do {
      let captured = try await session.captureImage(.init(includeCaptions: false, encoding: .png))
      report.capturedDimensions = [captured.image.width, captured.image.height]
      if let w = captured.metadata.sourceVideoMetadata.width,
        let h = captured.metadata.sourceVideoMetadata.height
      {
        report.sourceDimensions = [Int(w), Int(h)]
        let expected =
          options.minimumVideoHeight.map { Int(h) < $0 ? ($0 + 1) / 2 * 2 : Int(h) } ?? Int(h)
        guard report.videoDimensions?.last == expected else {
          throw NSError(
            domain: "MinimumVideoHeightProbe", code: 1,
            userInfo: [NSLocalizedDescriptionKey: "displayed video did not satisfy minimum height"])
        }
      }
      if let png = captured.encodedData {
        try png.write(
          to: options.report.deletingPathExtension().appendingPathExtension("png"), options: .atomic
        )
      }
    } catch { report.captureFailure = String(describing: error) }
    let needsCaptions = catalog.tracks.contains { $0.kind == .caption }
    passed =
      report.videoFrames > 0 && report.audioSamples > 0 && report.clockAdvances > 1
      && report.videoDimensions != nil && report.captureFailure == nil
      && (!needsCaptions || !report.captionCanvases.isEmpty)
    report.status = passed ? "completed" : "incomplete"
  } catch { report.failure = String(describing: error) }
  do {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  } catch {
    print("minimum-height report failed: \(error)")
    passed = false
  }
  if .now < deadline { try? await Task.sleep(until: deadline) }
  await session.stop()
  return passed
}
