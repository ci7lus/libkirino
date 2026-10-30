// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Foundation
import KirinoPlayer

@MainActor func runDVRScenario(options: Options, show: (PlaybackSession) -> NSWindow) async -> Bool
{
  if ["snapshot-limit", "reader-limit", "capture-restart", "source-switch"].contains(
    options.dvrScenario ?? "")
  {
    return await runDVRRecoveryScenario(options: options, show: show)
  }
  var report: [String: Any] = [
    "schema": 1, "scenario": "dvr", "status": "running",
    "mode": options.dvrScenario ?? "immediate", "pid": ProcessInfo.processInfo.processIdentifier,
    "audibleRequested": options.audible, "physicalDisplayCapture": false,
    "processAudioCapture": false,
  ]
  var phases: [[String: Any]] = []
  let session = await PlaybackSession()
  func save(_ phase: String) throws {
    report["phase"] = phase
    phases.append(["phase": phase, "uptimeSeconds": ProcessInfo.processInfo.systemUptime])
    report["phaseEvents"] = phases
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    try JSONSerialization.data(withJSONObject: report, options: [.prettyPrinted, .sortedKeys])
      .write(to: options.report, options: .atomic)
  }
  func position(_ p: DVRPosition) -> [String: Any] {
    [
      "source": p.sourceID.value, "pts": p.time.value, "timescale": p.time.timescale,
      "timelineEpoch": p.time.epoch,
    ]
  }
  do {
    report["fixtureSHA256"] = SHA256.hash(data: try Data(contentsOf: options.fixture)).map {
      String(format: "%02x", $0)
    }.joined()
    guard let url = options.liveURL else { throw PlaybackFailure.invalidValue }
    await session.setMuted(!options.audible)
    try await session.setVolume(options.gain)
    let window = show(session)
    report["windowID"] = window.windowNumber
    try save("opening")
    let buffers = PlaybackBufferConfiguration(
      pastBufferBytes: 64 * 1024 * 1024,
      futureBufferBytes: options.dvrScenario?.hasPrefix("sealed") == true ? 0 : 128 * 1024 * 1024)
    _ = try await session.prepare(
      PlaybackSourceContext(.http(HTTPRequest(url: url, kind: .live))), buffering: buffers,
      resourceLimits: .init(maxTotalBytes: 224 * 1024 * 1024))
    guard let owner = await session.dvrSession else { throw PlaybackFailure.invalidState }
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(8)
    while ContinuousClock.now < deadline {
      let shown = await session.presentationInformation()
      if shown.identity != nil && shown.unavailable == nil { break }
      try await Task.sleep(for: .milliseconds(20))
    }
    guard await session.presentationInformation().identity != nil else {
      throw PlaybackFailure.invalidState
    }
    try save("live")
    try await Task.sleep(for: .seconds(options.beforePauseDelay))
    let held = try await owner.snapshot()
    report["beforeEntryStatus"] = dvrStatusReport(await owner.status())
    let recording: TSWriteJob?
    if options.dvrScenario == "sealed-recording" {
      recording = try await owner.record(
        from: .liveEdge,
        to: options.report.deletingPathExtension().appendingPathExtension("record.ts"))
    } else {
      recording = nil
    }
    let snapshot = try await session.enterDVR(owner)
    withExtendedLifetime(held) {}
    report["entryStatus"] = dvrStatusReport(await owner.status())
    let frozen = await session.presentationInformation()
    guard frozen.frozen, let frozenIdentity = frozen.identity else {
      throw PlaybackFailure.invalidState
    }
    report["frozenGeneration"] = frozenIdentity.scope.generation
    report["frozenPTS"] = frozenIdentity.pts.value
    report["window"] = String(describing: snapshot.window)
    report["reason"] = snapshot.reason.rawValue
    report["peakBytes"] = snapshot.peakBytes
    try save("frozen")
    try await Task.sleep(for: .seconds(options.duration))
    guard let range = snapshot.ranges.first else { throw PlaybackFailure.invalidState }
    let savedURL = options.report.deletingPathExtension().appendingPathExtension("ts")
    let export = try await owner.export(range, to: savedURL)
    let saved = await export.result()
    guard saved.end == .completed, saved.completePacketBytes > 0 else {
      throw PlaybackFailure.failed(code: -1)
    }
    report["savedFile"] = savedURL.lastPathComponent
    report["savedBytes"] = saved.completePacketBytes
    report["request"] = position(range.begin)
    report["resultSource"] = saved.sourceObservation.source.value
    report["savedBootstrapReason"] = saved.bootstrapReason.rawValue
    let played = try await session.playDVR(owner, at: range.begin)
    report["historyRequested"] = position(played.requested)
    report["historyActual"] = position(played.actual)
    report["historyEpoch"] = played.presentationEpoch
    try save("history")
    try await Task.sleep(for: .seconds(options.duration))
    if options.dvrScenario?.hasPrefix("sealed") == true {
      do {
        _ = try await session.returnToLive(mode: .catchUp(rate: 2))
        throw PlaybackFailure.invalidState
      } catch PlaybackFailure.dvr(let failure) {
        guard case .native(_, .some(.futureLimit)) = failure.context.cause else { throw failure }
        report["sealedCatchUpRejected"] = true
      }
    }
    report["beforeReturn"] = try JSONSerialization.jsonObject(
      with: JSONEncoder().encode(await session.observation()))
    try save("returning")
    let returned = try await withThrowingTaskGroup(of: DVRReturnResult.self) { group in
      group.addTask {
        try await session.returnToLive(
          mode: options.dvrScenario == "catch-up" ? .catchUp(rate: 2) : .immediate)
      }
      group.addTask {
        try await Task.sleep(for: .seconds(30))
        throw PlaybackFailure.limit
      }
      defer { group.cancelAll() }
      return try await group.next()!
    }
    report["returnReason"] = String(describing: returned.reason)
    report["afterReturn"] = try JSONSerialization.jsonObject(
      with: JSONEncoder().encode(await session.observation()))
    if let actual = returned.actual { report["returnActual"] = position(actual) }
    try save("returned")
    let observation = await session.observation()
    let start = await session.presentationInformation().position
    try await Task.sleep(for: .seconds(max(options.duration, 20)))
    let end = await session.observation()
    report["continuedVideoFrames"] = end.videoFrames - observation.videoFrames
    report["continuedAudioSamples"] = end.audioSamples - observation.audioSamples
    if let start, let finish = await session.presentationInformation().position {
      report["continuedClockSeconds"] =
        Double(finish.value) / Double(finish.timescale) - Double(start.value)
        / Double(start.timescale)
    }
    guard end.videoFrames > observation.videoFrames, end.audioSamples > observation.audioSamples
    else { throw PlaybackFailure.invalidState }
    if let recording {
      try await recording.finish()
      let result = await recording.result()
      report["recordedBytes"] = result.completePacketBytes
      guard result.completePacketBytes > 0, result.completePacketBytes % 188 == 0 else {
        throw PlaybackFailure.invalidState
      }
    }
    report["finalStatus"] = dvrStatusReport(await owner.status())
    report["displayedVideoFrames"] = await session.observation().videoFrames
    report["finalPeakBytes"] = try await owner.snapshot().peakBytes
    report["maxTotalBytes"] = 224 * 1024 * 1024
    await session.stop()
    report["status"] = "completed"
    try save("stopped")
    return true
  } catch {
    report["status"] = "failed"
    report["failure"] = String(describing: error)
    report["failureObservation"] = try? JSONSerialization.jsonObject(
      with: JSONEncoder().encode(await session.observation()))
    await session.stop()
    try? save("failed")
    return false
  }
}
