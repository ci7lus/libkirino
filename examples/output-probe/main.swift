// SPDX-License-Identifier: MPL-2.0
// Validation driver compiled with the output sources and synthetic test samples.
import AVFoundation
import Foundation

@OutputActor private final class ProbeEvents {
  var pending: [OutputEvent] = []
  var automaticFlushes = 0
  var routeChanges = 0
  var failed = false
  func add(_ event: OutputEvent) {
    if pending.count == 64 {
      failed = true
      return
    }
    pending.append(event)
    switch event {
    case .automaticFlush: automaticFlushes += 1
    case .routeChanged: routeChanges += 1
    case .failed: failed = true
    }
  }
}

@main struct OutputProbe {
  @MainActor static func main() async { await run() }
  @OutputActor private static func run() async {
    do {
      var report = ".local/reports/apple/output-probe.json"
      var audible = false
      var index = 1
      let args = CommandLine.arguments
      while index < args.count {
        if args[index] == "--audible" {
          audible = true
          index += 1
        } else if args[index] == "--report", index + 1 < args.count {
          report = args[index + 1]
          index += 2
        } else {
          throw ProbeError.invalidArguments
        }
      }
      let surface = await VideoSurface()
      let driver = AppleRendererBackend(video: surface.renderer)
      let output = AppleOutput(backend: driver)
      output.setVolume(audible ? 0.3 : 0, muted: !audible)
      let notifications = ProbeEvents()
      let listener = Task { @OutputActor in
        for await event in output.events { notifications.add(event) }
      }
      defer { listener.cancel() }
      var results: [[String: Any]] = []
      var epoch: UInt64 = 0
      for rate in [0.5, 1.0, 2.0] {
        var measured = false
        for _ in 0..<4 {
          epoch += 1
          notifications.pending.removeAll()
          await output.flush(at: .zero, epoch: epoch)
          let audio = try SyntheticSamples.audio(frames: 96000)
          let video = try SyntheticSamples.video()
          guard output.enqueueAudio(audio, epoch: epoch) == .accepted,
            output.enqueueVideo(video, output: .normal, epoch: epoch) == .accepted
          else { throw ProbeError.enqueueFailed }
          output.setRate(rate, at: .zero)
          let deadline = ContinuousClock.now + .seconds(2)
          while CMTimeGetSeconds(output.currentTime) < 0.03 && ContinuousClock.now < deadline
            && notifications.pending.isEmpty
          {
            try await Task.sleep(for: .milliseconds(5))
          }
          if notifications.failed { throw ProbeError.rendererFailed }
          if !notifications.pending.isEmpty { continue }
          guard CMTimeGetSeconds(output.currentTime) >= 0.03 else {
            throw ProbeError.clockDidNotStart
          }
          try await Task.sleep(for: .milliseconds(100))
          let hostStart = CMClockGetTime(CMClockGetHostTimeClock())
          let mediaStart = output.currentTime
          try await Task.sleep(for: .milliseconds(250))
          let hostElapsed = CMTimeGetSeconds(
            CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), hostStart))
          let mediaElapsed = CMTimeGetSeconds(CMTimeSubtract(output.currentTime, mediaStart))
          if !notifications.pending.isEmpty { continue }
          let observed = mediaElapsed / hostElapsed
          guard observed.isFinite, abs(observed - rate) < rate * 0.1 else {
            throw ProbeError.wrongClockRate
          }
          output.setRate(0, at: .invalid)
          results.append([
            "requested_rate": rate, "observed_rate": observed,
            "audio_time": CMTimeGetSeconds(CMTimebaseGetTime(driver.audio.timebase)),
            "video_time": CMTimeGetSeconds(CMTimebaseGetTime(driver.video.timebase)),
            "clock_validated": true,
            "pitch_validation": "unperformed",
            "external_frequency_hz": NSNull(), "external_silence_measurement": "unperformed",
          ])
          measured = true
          break
        }
        guard measured else { throw ProbeError.repeatedAutomaticFlush }
      }
      let json: [String: Any] = [
        "schema": 1, "rates": results, "audible": audible,
        "configured_pitch_algorithm": driver.audio.audioTimePitchAlgorithm.rawValue,
        "automatic_flushes": notifications.automaticFlushes,
        "route_changes": notifications.routeChanges,
        "physical_route_change_validation": "unperformed",
        "speaker_pitch_validation": "unperformed",
      ]
      let url = URL(fileURLWithPath: report)
      try FileManager.default.createDirectory(
        at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
      try JSONSerialization.data(withJSONObject: json, options: [.prettyPrinted, .sortedKeys])
        .write(
          to: url)
      print("PASS output clock 3; pitch/physical route change UNPERFORMED")
    } catch {
      fputs("FAIL output probe: \(error)\n", stderr)
      exit(1)
    }
  }
  enum ProbeError: Error {
    case invalidArguments, enqueueFailed, rendererFailed, clockDidNotStart, wrongClockRate,
      repeatedAutomaticFlush
  }
}
