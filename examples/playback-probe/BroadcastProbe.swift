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
}
private func elapsedMilliseconds(_ begin: ContinuousClock.Instant) -> Double {
  let value = begin.duration(to: .now).components
  return Double(value.seconds) * 1000 + Double(value.attoseconds) / 1e15
}

@MainActor func runBroadcastProbe(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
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
    _ = try await session.prepare(.file(options.fixture))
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

@MainActor func runSpecializedScenario(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
  if options.scenario == "broadcast-data" {
    return await runBroadcastProbe(options: options, show: show)
  }
  return await runPresentationScenario(options: options, show: show)
}
