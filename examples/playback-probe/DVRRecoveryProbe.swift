// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Foundation
import KirinoPlayer

func dvrStatusReport(_ status: DVRStatus) -> [String: Any] {
  [
    "lifecycle": String(describing: status.lifecycle), "captureActive": status.captureActive,
    "historyID": status.dvrID as Any? ?? NSNull(),
    "sourceID": status.sourceID?.value as Any? ?? NSNull(),
    "receptionID": status.receptionID as Any? ?? NSNull(),
    "connectionRevision": status.connectionRevision as Any? ?? NSNull(),
    "window": String(describing: status.window), "reason": status.reason.rawValue,
    "usedBytes": status.memory.usedBytes, "reservedBytes": status.memory.reservedBytes,
    "readerCount": status.readerCount, "jobCount": status.jobCount,
    "recordingAvailability": String(describing: status.recordingAvailability),
    "lastReceiveEnd": String(describing: status.lastReceiveEnd),
    "lastHistoryEnd": String(describing: status.lastHistoryEnd),
  ]
}
func dvrFailureReport(_ failure: DVRFailure) -> [String: Any] {
  [
    "kind": String(describing: failure.kind),
    "operation": String(describing: failure.context.operation),
    "stage": String(describing: failure.context.stage),
    "cause": String(describing: failure.context.cause),
    "resource": String(describing: failure.context.resource),
    "restoration": String(describing: failure.context.restorationFailure),
    "inputTermination": String(describing: failure.context.inputTermination),
    "status": failure.context.status.map(dvrStatusReport) as Any? ?? NSNull(),
  ]
}
private actor ProbeDVRHeaders {
  var released = false
  var waiters: [CheckedContinuation<Void, Never>] = []
  func headers() async -> [String: String] {
    if !released { await withCheckedContinuation { waiters.append($0) } }
    return [:]
  }
  func release() {
    released = true
    let pending = waiters
    waiters = []
    for waiter in pending { waiter.resume() }
  }
}
@MainActor func runDVRRecoveryScenario(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
  let mode = options.dvrScenario!
  let session = await PlaybackSession()
  var input: LiveInputSession?
  var owner: DVRSession?
  var report: [String: Any] = [
    "schema": 1, "scenario": "dvr-recovery", "mode": mode, "status": "running",
    "pid": ProcessInfo.processInfo.processIdentifier, "physicalDisplayCapture": false,
    "processAudioCapture": false,
  ]
  func save(_ phase: String) throws {
    report["phase"] = phase
    report["uptimeSeconds"] = ProcessInfo.processInfo.systemUptime
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    try JSONSerialization.data(withJSONObject: report, options: [.sortedKeys, .prettyPrinted])
      .write(to: options.report, options: .atomic)
  }
  func open(_ url: URL, snapshotLimit: Bool, readerLimit: Bool, captureLimit: Bool) async throws
    -> (LiveInputSession, DVRSession)
  {
    let headers = ProbeDVRHeaders()
    let ingress = captureLimit ? 65536 : 4 << 20
    let live = try LiveInputSession(
      request: .init(url: url, kind: .live, headers: { await headers.headers() }),
      configuration: .init(
        maxTotalBytes: 240 << 20, liveReaderBytes: 8 << 20, dvrIngressBytes: ingress))
    var limits = DVRResourceLimits(maxTotalBytes: 224 << 20)
    if snapshotLimit { limits.snapshotBytes = 512 }
    if readerLimit { limits.readerBytes = 1 }
    let dvr = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 64 << 20, futureBufferBytes: 128 << 20),
        resourceLimits: limits))
    let capture = Task { try await dvr.start(live) }
    let playback = Task { try await session.prepare(live) }
    let deadline = ContinuousClock.now + .seconds(5)
    let expected = (224 << 20) + (8 << 20) + ingress + 65536
    while await live.statistics().reservedBytes < expected, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(5))
    }
    await headers.release()
    do {
      try await capture.value
      _ = try await playback.value
    } catch {
      _ = await dvr.cancel()
      throw error
    }
    try await session.play()
    return (live, dvr)
  }
  func record(_ dvr: DVRSession, suffix: String) async throws {
    let path = options.report.deletingPathExtension().appendingPathExtension(suffix + ".ts")
    let job = try await dvr.record(from: .liveEdge, to: path)
    try await Task.sleep(for: .seconds(2))
    try await job.finish()
    let saved = await job.result()
    let bytes = try Data(contentsOf: path)
    guard saved.completePacketBytes > 0, saved.completePacketBytes % 188 == 0,
      UInt64(bytes.count) == saved.completePacketBytes
    else { throw PlaybackFailure.invalidState }
    for offset in stride(from: 0, to: bytes.count, by: 188) {
      guard bytes[offset] == 0x47 else { throw PlaybackFailure.invalidState }
    }
    report[suffix + "Bytes"] = saved.completePacketBytes
    report[suffix + "SHA256"] = SHA256.hash(data: bytes).map { String(format: "%02x", $0) }.joined()
  }
  do {
    guard let url = options.liveURL else { throw PlaybackFailure.invalidValue }
    await session.setMuted(!options.audible)
    try await session.setVolume(options.gain)
    let window = show(session)
    report["windowID"] = window.windowNumber
    try save("opening")
    (input, owner) = try await open(
      url, snapshotLimit: mode == "snapshot-limit", readerLimit: mode == "reader-limit",
      captureLimit: mode == "capture-restart")
    guard input != nil, let dvr = owner else { throw PlaybackFailure.invalidState }
    let shown = ContinuousClock.now + .seconds(8)
    while await session.presentationInformation().identity == nil, ContinuousClock.now < shown {
      try await Task.sleep(for: .milliseconds(20))
    }
    guard await session.presentationInformation().identity != nil else {
      throw PlaybackFailure.invalidState
    }
    try save("live")
    if mode == "capture-restart" {
      try save("awaiting-capture-failure")
      let deadline = ContinuousClock.now + .seconds(12)
      while await dvr.status().lifecycle != .failed, ContinuousClock.now < deadline {
        try await Task.sleep(for: .milliseconds(20))
      }
      let failed = await dvr.status()
      guard failed.lifecycle == .failed else { throw PlaybackFailure.invalidState }
      report["captureFailure"] = dvrStatusReport(failed)
      try save("capture-failed")
      try await Task.sleep(for: .milliseconds(500))
      try save("capture-restart-ready")
      let restarted = try await dvr.restartReception()
      report["restart"] = String(describing: restarted)
      guard await dvr.status().lifecycle == .receiving else { throw PlaybackFailure.invalidState }
      try save("restarted")
    } else if mode == "source-switch" {
      try await record(dvr, suffix: "firstRecording")
      await session.stop()
      _ = await dvr.cancel()
      var next = url
      next.appendPathComponent("second")
      (input, owner) = try await open(
        next, snapshotLimit: false, readerLimit: false, captureLimit: false)
      report["previousDVRSourceID"] = (await dvr.status()).sourceID?.value
      report["newDVRSourceID"] = (await owner?.status())?.sourceID?.value
      guard (await owner?.status())?.sourceID != (await dvr.status()).sourceID else {
        throw PlaybackFailure.invalidState
      }
      report["sourceChanged"] = true
      try save("source-replaced")
    } else {
      let held = try await dvr.snapshot()
      guard !held.ranges.isEmpty else { throw PlaybackFailure.invalidState }
      report["beforeEntry"] = dvrStatusReport(await dvr.status())
      do {
        _ = try await session.enterDVR(dvr)
        throw PlaybackFailure.invalidState
      } catch PlaybackFailure.dvr(let failure) {
        guard failure.kind == .limit else { throw failure }
        report["entryFailure"] = dvrFailureReport(failure)
      }
      withExtendedLifetime(held) {}
      let recovered = await dvr.status()
      guard recovered.window == .rolling, recovered.captureActive, await session.state == .playing
      else { throw PlaybackFailure.invalidState }
      report["recovered"] = dvrStatusReport(recovered)
      try save("entry-recovered")
    }
    guard let current = owner, let currentInput = input else { throw PlaybackFailure.invalidState }
    try await record(current, suffix: "recording")
    let before = await session.observation()
    let clock = await session.presentationInformation().position
    try save("continuing")
    try await Task.sleep(for: .seconds(max(20, options.duration)))
    let after = await session.observation()
    report["continuedVideoFrames"] = after.videoFrames - before.videoFrames
    report["continuedAudioSamples"] = after.audioSamples - before.audioSamples
    if let clock, let end = await session.presentationInformation().position {
      report["continuedClockSeconds"] =
        Double(end.value) / Double(end.timescale) - Double(clock.value) / Double(clock.timescale)
    }
    let stats = await currentInput.statistics()
    report["activeHTTPRequests"] = stats.activeHTTPRequests
    report["inputPeakBytes"] = stats.peakBytes
    report["finalStatus"] = dvrStatusReport(await current.status())
    guard after.videoFrames > before.videoFrames, after.audioSamples > before.audioSamples,
      stats.activeHTTPRequests <= 1, stats.peakBytes <= 240 << 20
    else { throw PlaybackFailure.invalidState }
    await session.stop()
    _ = await current.cancel()
    report["status"] = "completed"
    try save("stopped")
    return true
  } catch {
    report["status"] = "failed"
    report["failure"] = String(describing: error)
    if let failure = error as? DVRFailure { report["failureContext"] = dvrFailureReport(failure) }
    if let owner { report["failureStatus"] = dvrStatusReport(await owner.status()) }
    await session.stop()
    if let owner { _ = await owner.cancel() }
    try? save("failed")
    return false
  }
}
