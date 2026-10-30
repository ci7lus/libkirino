// SPDX-License-Identifier: MPL-2.0
import AppKit
import CoreMedia
import Foundation
import KirinoPlayer

private struct DisplayObservationProbeSample: Encodable {
  let phase: String
  let visible: Bool
  let occluded: Bool
  let observation: PlaybackObservation
}

private struct DisplayObservationProbeReport: Encodable {
  let scenario = "display-observation"
  let os = ProcessInfo.processInfo.operatingSystemVersionString
  var samples: [DisplayObservationProbeSample] = []
  var heldBufferSurvivesStop = false
  var failure: String?
}

@MainActor func runPresentationScenario(
  options: Options, show: (PlaybackSession) -> NSWindow
) async -> Bool {
  if options.scenario == "minimum-video-height" {
    return await runMinimumVideoHeightProbe(options: options, show: show)
  }
  if options.scenario == "captions" {
    return await runCaptionProbe(options: options, show: show)
  }
  if options.scenario == "image-capture" {
    return await runImageCaptureProbe(options: options, show: show)
  }
  return await runDisplayObservationProbe(options: options, show: show)
}

@MainActor func runDisplayObservationProbe(
  options: Options, show: (PlaybackSession) -> NSWindow
) async -> Bool {
  var report = DisplayObservationProbeReport()
  let session = await PlaybackSession()
  do {
    _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
    await session.setMuted(true)
    let window = show(session)
    try await session.play()
    for _ in 0..<30 {
      try await Task.sleep(for: .milliseconds(50))
      let observation = await session.observation()
      report.samples.append(
        DisplayObservationProbeSample(
          phase: "playing",
          visible: window.isVisible,
          occluded: !window.occlusionState.contains(.visible), observation: observation))
    }
    await session.pause()
    try await Task.sleep(for: .milliseconds(100))
    for _ in 0..<10 {
      report.samples.append(
        DisplayObservationProbeSample(
          phase: "paused",
          visible: window.isVisible, occluded: !window.occlusionState.contains(.visible),
          observation: await session.observation()))
      try await Task.sleep(for: .milliseconds(50))
    }
    let held = session.displayLayer?.sampleBufferRenderer.displayedPixelBuffer()
    await session.stop()
    if let held {
      report.heldBufferSurvivesStop =
        CVPixelBufferGetWidth(held) > 0
        && CVPixelBufferGetDataSize(held) > 0
    }
    window.orderOut(nil)
  } catch {
    report.failure = String(describing: error)
    await session.stop()
  }
  do {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  } catch { return false }
  return report.failure == nil && !report.samples.isEmpty
}
