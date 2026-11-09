// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Foundation
import KirinoPlayer

private struct BroadcastProbeReport: Encodable {
  let schema = 1
  let scenario = "broadcast-data"
  let mode: String
  let pid = ProcessInfo.processInfo.processIdentifier
  let sourceSHA256: String
  let audible: Bool
  let requestedModules = 128
  let requestedResources = 2048
  let resourceBodyBytes = 1024
  var status = "failed"
  var failure: String?
  var runtimeImages: [RuntimeImage] = []
  var startupMilliseconds: Double?
  var fullMetadataMilliseconds: Double?
  var beforePoll, afterPoll, final: BroadcastWorkStatistics?
  var bodyByteCounts: [Int] = []
  var bodyHashes: [String] = []
  var audioFramesBefore: Int64 = 0
  var audioFramesAfter: Int64 = 0
  var heldGroups = 0
  var pauseMilliseconds: Double?
  var cancelMilliseconds: Double?
  var oldEpochAcquisitions = 0
  var observedGap = false
  var windowID = 0
  var runtimeEnd: [RuntimeImage] = []
  var sourceUnchanged = false
  var ended = false
  var acquisitionCycles = 0
  var displayedObservations = 0
  var peakChargedBytes: UInt64 = 0
}
private func elapsedMilliseconds(_ begin: ContinuousClock.Instant) -> Double {
  let value = begin.duration(to: .now).components
  return Double(value.seconds) * 1000 + Double(value.attoseconds) / 1e15
}

@MainActor func runBroadcastProbe(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
  if options.broadcastMode == "continuity" {
    return await runBroadcastContinuity(options: options, show: show)
  }
  var report = BroadcastProbeReport(
    mode: options.broadcastMode,
    sourceSHA256: (try? sourceHash(options.fixture)) ?? "", audible: options.audible)
  let session = await PlaybackSession()
  do {
    report.runtimeImages = try runtimeImages()
    report.audioFramesBefore = Int64(await session.observation().audioSamples)
    let begin = ContinuousClock.now
    await session.setBroadcastRequest(.init(information: [.catalog, .resources]))
    await session.setMuted(!options.audible)
    _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
    let window = show(session)
    _ = window
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(15)
    var statistics = try await session.broadcastStatistics()
    while (statistics.scope["resourceCount"] != 2048
      || statistics.scope["resourcesAvailable"] != 1) && ContinuousClock.now < deadline
    {
      try await Task.sleep(for: .milliseconds(10))
      statistics = try await session.broadcastStatistics()
    }
    guard statistics.scope["moduleCount"] == 128, statistics.scope["resourceCount"] == 2048,
      statistics.scope["resourcesAvailable"] == 1
    else {
      throw NSError(
        domain: "BroadcastProbe", code: 1,
        userInfo: [NSLocalizedDescriptionKey: "requested workload was not acquired"])
    }
    report.startupMilliseconds = elapsedMilliseconds(begin)
    report.observedGap = statistics.scope["ingressGaps"] != 0
    var snapshot: BroadcastSnapshot?
    if options.broadcastMode != "collection" {
      let metadataBegin = ContinuousClock.now
      snapshot = try await session.broadcastSnapshot()
      report.fullMetadataMilliseconds = elapsedMilliseconds(metadataBegin)
      guard snapshot!.modules.reduce(0, { $0 + $1.resources.count }) == 2048 else {
        throw NSError(domain: "BroadcastProbe", code: 2)
      }
      report.beforePoll = try await session.broadcastStatistics()
      for _ in 0..<10000 { _ = try await session.broadcastSnapshot() }
      report.afterPoll = try await session.broadcastStatistics()
    } else {
      report.beforePoll = statistics
      for _ in 0..<10000 { _ = try await session.broadcastStatistics() }
      report.afterPoll = try await session.broadcastStatistics()
    }
    if options.broadcastMode == "bodies", let snapshot {
      for module in snapshot.modules {
        let acquired = try await session.module(module.key)
        for resource in acquired.resources {
          let body = try resource.copyBody()
          report.bodyByteCounts.append(body.count)
          report.bodyHashes.append(
            SHA256.hash(data: body).map { String(format: "%02x", $0) }.joined())
        }
      }
    }
    if options.broadcastMode == "isolation", let key = snapshot?.modules.first?.key {
      var held: [BroadcastModuleSnapshot] = []
      for _ in 0..<128 {
        do {
          held.append(try await session.module(key, timeout: .milliseconds(10)))
        } catch BroadcastAccessError.deadline { break } catch BroadcastAccessError.limited {
          break
        }
      }
      report.heldGroups = held.count
      let pause = ContinuousClock.now
      await session.pause()
      report.pauseMilliseconds = elapsedMilliseconds(pause)
      let cancel = ContinuousClock.now
      await session.stop()
      report.cancelMilliseconds = elapsedMilliseconds(cancel)
      do {
        _ = try await session.module(key, timeout: .milliseconds(10))
        report.oldEpochAcquisitions += 1
      } catch BroadcastAccessError.disabled {} catch BroadcastAccessError.stale {}
      held.removeAll()
    } else {
      let finish = ContinuousClock.now + .seconds(options.duration)
      while ContinuousClock.now < finish {
        try await Task.sleep(for: .milliseconds(20))
        if await session.state == .ended { break }
      }
    }
    report.audioFramesAfter = Int64(await session.observation().audioSamples)
    report.final = try await session.broadcastStatistics()
    await session.stop()
    report.status = "completed"
  } catch {
    report.failure = String(describing: error)
    report.final = try? await session.broadcastStatistics()
    await session.stop()
  }
  do {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  } catch { return false }
  return report.status == "completed"
}

@MainActor private func runBroadcastContinuity(
  options: Options, show: (PlaybackSession) -> NSWindow
) async -> Bool {
  var report = BroadcastProbeReport(
    mode: "continuity", sourceSHA256: (try? sourceHash(options.fixture)) ?? "",
    audible: options.audible)
  let session = await PlaybackSession()
  let encoder = JSONEncoder()
  encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
  func publish() throws {
    try encoder.encode(report).write(to: options.report, options: .atomic)
  }
  do {
    guard options.audible else { throw CocoaError(.validationMissingMandatoryProperty) }
    report.runtimeImages = try runtimeImages()
    await session.setBroadcastRequest(.init(information: [.catalog, .resources]))
    await session.setMuted(false)
    _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
    let window = show(session)
    report.windowID = window.windowNumber
    report.status = "ready"
    try publish()
    let gate = options.report.deletingPathExtension().appendingPathExtension("go")
    let readyDeadline = ContinuousClock.now + .seconds(20)
    while !FileManager.default.fileExists(atPath: gate.path) {
      guard ContinuousClock.now < readyDeadline else { throw CocoaError(.fileReadUnknown) }
      try await Task.sleep(for: .milliseconds(10))
    }
    try await session.play()
    report.status = "running"
    let deadline = ContinuousClock.now + .seconds(options.duration)
    var previousPTS: PlaybackTime?
    while ContinuousClock.now < deadline {
      let state = await session.state
      guard state != .failed else { throw CocoaError(.fileReadCorruptFile) }
      let observation = await session.observation()
      if let pts = observation.displayedVideoPTS, pts != previousPTS {
        report.displayedObservations += 1
        previousPTS = pts
      }
      let statistics = try await session.broadcastStatistics()
      report.peakChargedBytes = max(
        report.peakChargedBytes, statistics.retained["totalChargedBytes"] ?? 0)
      if statistics.scope["resourceCount"] == 2048,
        statistics.scope["resourcesAvailable"] == 1
      {
        let snapshot = try await session.broadcastSnapshot()
        for module in snapshot.modules {
          let acquired = try await session.module(module.key)
          for resource in acquired.resources {
            let body = try resource.copyBody()
            guard body.count == 1024 else { throw CocoaError(.fileReadCorruptFile) }
            if report.acquisitionCycles == 0 {
              report.bodyByteCounts.append(body.count)
              report.bodyHashes.append(
                SHA256.hash(data: body).map { String(format: "%02x", $0) }.joined())
            }
          }
        }
        report.acquisitionCycles += 1
      }
      if state == .ended {
        report.ended = true
        break
      }
      try await Task.sleep(for: .milliseconds(20))
    }
    guard report.ended, report.acquisitionCycles > 1 else {
      throw CocoaError(.fileReadUnknown)
    }
    report.audioFramesAfter = Int64(await session.observation().audioSamples)
    report.final = try await session.broadcastStatistics()
    report.runtimeEnd = try runtimeImages()
    report.sourceUnchanged = try sourceHash(options.fixture) == report.sourceSHA256
    report.status = "completed"
    try publish()
    let finish = options.report.deletingPathExtension().appendingPathExtension("finish")
    let finishDeadline = ContinuousClock.now + .seconds(20)
    while !FileManager.default.fileExists(atPath: finish.path),
      ContinuousClock.now < finishDeadline
    {
      try await Task.sleep(for: .milliseconds(20))
    }
  } catch {
    report.status = "failed"
    report.failure = String(describing: error)
    try? publish()
  }
  await session.stop()
  return report.status == "completed"
}

@MainActor func runSpecializedScenario(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
  if options.scenario == "dvr" { return await runDVRScenario(options: options, show: show) }
  if options.scenario == "commercial-skip" {
    return await runCommercialSkipProbe(options: options, show: show)
  }
  if options.scenario == "broadcast-observation" {
    return await runBroadcastObservation(options: options, show: show)
  }
  if options.scenario == "broadcast-data" {
    return await runBroadcastProbe(options: options, show: show)
  }
  return await runPresentationScenario(options: options, show: show)
}

private struct BroadcastObservationReport: Encodable {
  let schema = 1
  let scenario = "broadcast-observation"
  let inputPolicy = "repeated-finite-source"
  let presentationEvidence = "supply-and-common-clock; physical-display-and-sound-unverified"
  let sourceSHA256: String
  let runtimeStart: [RuntimeImage]
  var runtimeEnd: [RuntimeImage] = []
  var sourceUnchanged = false
  var elapsedSeconds = 0.0
  var status = "running"
  var failure: String?
  var replays = 0, samples = 0
  var audioFrames: Int64 = 0
  var videoFrames = 0
  var clockAdvances = 0
  var peakChargedBytes: UInt64 = 0
  var peakModules: UInt64 = 0, peakResources: UInt64 = 0
  var latest: BroadcastWorkStatistics?
}
@MainActor private func runBroadcastObservation(
  options: Options, show: (PlaybackSession) -> NSWindow
) async -> Bool {
  let session = await PlaybackSession()
  var report = BroadcastObservationReport(
    sourceSHA256: (try? sourceHash(options.fixture)) ?? "",
    runtimeStart: (try? runtimeImages()) ?? [])
  let begin = ContinuousClock.now
  func save() throws {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  }
  do {
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    await session.setMuted(!options.audible)
    _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
    let window = show(session)
    window.level = .normal
    window.orderBack(nil)
    try await session.play()
    var previous = await session.observation()
    var lastSave = ContinuousClock.now
    while elapsedMilliseconds(begin) < options.duration * 1000 {
      try await Task.sleep(for: .milliseconds(100))
      let current = await session.observation()
      report.elapsedSeconds = elapsedMilliseconds(begin) / 1000
      report.samples += 1
      if current.generation == previous.generation {
        report.audioFrames += Int64(max(0, current.audioSamples - previous.audioSamples))
        report.videoFrames += max(0, current.videoFrames - previous.videoFrames)
        if current.position.valid, previous.position.valid,
          Double(current.position.value) / Double(current.position.timescale) > Double(
            previous.position.value) / Double(previous.position.timescale)
        {
          report.clockAdvances += 1
        }
      }
      let statistics = try await session.broadcastStatistics()
      report.latest = statistics
      report.peakChargedBytes = max(
        report.peakChargedBytes, statistics.retained["totalChargedBytes"] ?? 0)
      report.peakModules = max(report.peakModules, statistics.scope["moduleCount"] ?? 0)
      report.peakResources = max(report.peakResources, statistics.scope["resourceCount"] ?? 0)
      guard report.peakChargedBytes <= 64 * 1024 * 1024, current.limitsReached == 0,
        current.state != .failed
      else {
        throw NSError(domain: "BroadcastObservation", code: 1)
      }
      if current.state == .ended {
        report.replays += 1
        _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
        try await session.play()
        previous = await session.observation()
      } else {
        previous = current
      }
      if lastSave.duration(to: .now) >= .seconds(10) {
        try save()
        lastSave = .now
      }
    }
    report.runtimeEnd = try runtimeImages()
    report.sourceUnchanged = try sourceHash(options.fixture) == report.sourceSHA256
    guard report.sourceUnchanged, report.audioFrames > 0, report.clockAdvances > 0 else {
      throw NSError(domain: "BroadcastObservation", code: 2)
    }
    report.status = "completed"
  } catch {
    report.status = "failed"
    report.failure = String(describing: error)
  }
  await session.stop()
  do { try save() } catch { return false }
  return report.status == "completed"
}
