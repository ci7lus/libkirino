// SPDX-License-Identifier: MPL-2.0
import AppKit
import CoreMedia
import Foundation
import KirinoPlayer

// Drives manual commercial skip presses against a seekable source through the
// public API. `--fixture` names a plan file written by
// tests/probes/measure_commercial_skip.py; the source URL is in that plan.

private struct CommercialSkipPlan: Decodable {
  struct Press: Decodable {
    let id: String
    let kind: String
    let playFrom: Double
    let press: Double
  }
  let url: String
  let effort: String
  let window: Double?
  let presses: [Press]
}

private struct CommercialSkipPressReport: Encodable {
  let id: String
  let kind: String
  var outcome = "none"
  var reason: String?
  var requestedElapsed: Double
  var pressElapsed: Double?
  var originElapsed: Double?
  var targetElapsed: Double?
  var firstDisplayedElapsed: Double?
  var firstDisplayedAgainstTarget: Double?
  var wallStart: Double = 0
  var wallResult: Double = 0
  var wallFirstFrame: Double?
  var timeToResult: Double = 0
  var timeToFirstFrame: Double?
  var videoDisplayedEver = false
  var failure: String?
}

private struct CommercialSkipProbeReport: Encodable {
  let scenario = "commercial-skip"
  var status = "running"
  var failure: String?
  var presses: [CommercialSkipPressReport] = []
}

private func seconds(_ time: PlaybackTime?) -> Double? {
  guard let time, time.valid, time.timescale > 0 else { return nil }
  return Double(time.value) / Double(time.timescale)
}

private func wallNow() -> Double { Date().timeIntervalSince1970 }

private func describe(_ outcome: CommercialSkipResult.Outcome) -> (String, String?) {
  switch outcome {
  case .skipped(let reason):
    switch reason {
    case .gridEnded: return ("skipped", "gridEnded")
    case .budgetExhausted: return ("skipped", "budgetExhausted")
    case .readFailed: return ("skipped", "readFailed")
    case .sourceEnded: return ("skipped", "sourceEnded")
    }
  case .noBreakFound: return ("noBreakFound", nil)
  case .passed: return ("passed", nil)
  case .sourceChanged: return ("sourceChanged", nil)
  case .cancelled: return ("cancelled", nil)
  }
}

@MainActor func runCommercialSkipProbe(
  options: Options, show: (PlaybackSession) -> NSWindow
) async -> Bool {
  var report = CommercialSkipProbeReport()
  let save: (CommercialSkipProbeReport) -> Bool = { value in
    do {
      try FileManager.default.createDirectory(
        at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
      let encoder = JSONEncoder()
      encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
      try encoder.encode(value).write(to: options.report, options: .atomic)
      return true
    } catch { return false }
  }
  let session = await PlaybackSession()
  do {
    let plan = try JSONDecoder().decode(
      CommercialSkipPlan.self, from: Data(contentsOf: options.fixture))
    guard let url = URL(string: plan.url) else { throw PlaybackFailure.invalidValue }
    let effort: CommercialSkipSearchEffort =
      switch plan.effort {
      case "economical": .economical
      case "thorough": .thorough
      default: .automatic
      }
    try await session.setCommercialSkip(
      .init(searchEffort: effort, probeWindowSeconds: plan.window ?? 2.0))
    await session.setMuted(true)
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: url, kind: .recording))))
    _ = show(session)
    try await session.play()
    for press in plan.presses {
      try Task.checkCancellation()
      var row = CommercialSkipPressReport(
        id: press.id, kind: press.kind, requestedElapsed: press.press)
      do {
        _ = try await session.seek(
          toElapsed: PlaybackTime(value: Int64(press.playFrom * 1000), timescale: 1000),
          mode: .exact)
        let deadline = ProcessInfo.processInfo.systemUptime + (press.press - press.playFrom) + 30
        var position = await session.position()
        while (seconds(position.elapsed) ?? -1) < press.press,
          ProcessInfo.processInfo.systemUptime < deadline
        {
          try await Task.sleep(for: .milliseconds(20))
          position = await session.position()
        }
        row.pressElapsed = seconds(position.elapsed)
        let mediaOffset =
          (seconds(position.mediaTime) ?? 0) - (seconds(position.elapsed) ?? 0)
        let before = await session.observation()
        row.wallStart = wallNow()
        let begin = ProcessInfo.processInfo.systemUptime
        let result = try await session.skipCommercial()
        row.wallResult = wallNow()
        row.timeToResult = ProcessInfo.processInfo.systemUptime - begin
        let (outcome, reason) = describe(result.outcome)
        row.outcome = outcome
        row.reason = reason
        row.originElapsed = seconds(result.origin).map { $0 - mediaOffset }
        row.targetElapsed = seconds(result.target).map { $0 - mediaOffset }
        if result.target != nil {
          let limit = ProcessInfo.processInfo.systemUptime + 20
          while ProcessInfo.processInfo.systemUptime < limit {
            let observation = await session.observation()
            if observation.videoWasDisplayed,
              observation.generation != before.generation,
              observation.displayedWorkerGeneration == observation.generation,
              let shown = seconds(observation.displayedVideoPTS)
            {
              row.wallFirstFrame = wallNow()
              row.timeToFirstFrame = ProcessInfo.processInfo.systemUptime - begin
              row.firstDisplayedElapsed = shown - mediaOffset
              row.firstDisplayedAgainstTarget =
                shown - (seconds(result.target) ?? shown)
              row.videoDisplayedEver = true
              break
            }
            try await Task.sleep(for: .milliseconds(5))
          }
        }
      } catch {
        row.failure = String(describing: error)
      }
      report.presses.append(row)
      _ = save(report)
    }
    report.status = "completed"
  } catch {
    report.status = "failed"
    report.failure = String(describing: error)
  }
  await session.stop()
  return save(report) && report.status == "completed"
}
