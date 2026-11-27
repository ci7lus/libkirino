// SPDX-License-Identifier: MPL-2.0
import CryptoKit
import Darwin
import Foundation
import KirinoPlayer

@MainActor enum PlaybackPerformanceRun {
  struct Sample: Encodable {
    let wall, cpuSeconds: Double
    let clockSeconds: Double?
    let videoFrames, audioSamples: Int
    let state: String
    let diagnostics, limits: Int
    let rendererFailed, videoDisplayed, audioCoversClock: Bool
    let uiUpdates, informationUpdates, positionUpdates: Int
    let informationWork: InformationWorkStatistics
    let droppedVideoFrames, expiredAudioBuffers, temporaryAudioMissingEpisodes: Int
    let nonfiniteAudioSamples: UInt64
    let displayedSeconds: Double?
    #if DEBUG
      var loggerDroppedRecords: UInt64? = nil
      var loggerTruncatedSamples: UInt64? = nil
    #endif
  }
  struct Report: Encodable {
    var status = "running"
    var sourceUnchanged = false
    var failure: String?
    var samples: [Sample] = []
  }
  static func cpu() -> Double {
    var usage = rusage()
    getrusage(RUSAGE_SELF, &usage)
    return Double(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
      + Double(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1_000_000
  }
  static func hash(_ url: URL) throws -> SHA256.Digest {
    let input = try FileHandle(forReadingFrom: url)
    defer { try? input.close() }
    var hash = SHA256()
    while let data = try input.read(upToCount: 1024 * 1024), !data.isEmpty {
      hash.update(data: data)
    }
    return hash.finalize()
  }
  static func runIfRequested(model: PlayerModel, session: PlaybackSession) async {
    let env = ProcessInfo.processInfo.environment
    guard let fixture = env["KIRINO_PERFORMANCE_FIXTURE"],
      let output = env["KIRINO_PERFORMANCE_REPORT"]
    else { return }
    var report = Report()
    var code: Int32 = 1
    do {
      guard let seconds = env["KIRINO_PERFORMANCE_SECONDS"].flatMap(Int.init),
        (1...86400).contains(seconds)
      else { throw CocoaError(.validationMissingMandatoryProperty) }
      let source = URL(fileURLWithPath: fixture)
      let before = try hash(source)
      model.input.text = fixture
      model.live = false
      model.muted = true
      model.rate = 1
      await session.setMuted(true)
      await model.prepare()
      try await session.setRate(1)
      let begin = ProcessInfo.processInfo.systemUptime
      for index in 0...seconds {
        if index > 0 { try await Task.sleep(for: .seconds(1)) }
        let observation = await session.observation()
        var sample = Sample(
          wall: ProcessInfo.processInfo.systemUptime - begin, cpuSeconds: cpu(),
          clockSeconds: observation.position.valid
            ? Double(observation.position.value) / Double(observation.position.timescale) : nil,
          videoFrames: observation.videoFrames, audioSamples: observation.audioSamples,
          state: String(describing: observation.state), diagnostics: observation.diagnostics,
          limits: observation.limitsReached, rendererFailed: observation.rendererFailed,
          videoDisplayed: observation.videoWasDisplayed,
          audioCoversClock: observation.audioCoversClock,
          uiUpdates: model.performanceUIUpdates,
          informationUpdates: model.performanceInformationUpdates,
          positionUpdates: model.performancePositionUpdates,
          informationWork: observation.informationWork,
          droppedVideoFrames: observation.droppedVideoFrames,
          expiredAudioBuffers: observation.expiredAudioBuffers,
          temporaryAudioMissingEpisodes: observation.temporaryAudioMissingEpisodes,
          nonfiniteAudioSamples: observation.nonfiniteAudioSamples,
          displayedSeconds: observation.displayedVideoPTS.flatMap {
            $0.valid ? Double($0.value) / Double($0.timescale) : nil
          })
        #if DEBUG && os(macOS)
          let logger = model.diagnosticLog.statistics
          sample.loggerDroppedRecords = logger.loss.droppedRecords
          sample.loggerTruncatedSamples = logger.loss.truncatedSamples
        #endif
        report.samples.append(sample)
        if observation.state == .failed || observation.state == .ended { break }
      }
      report.sourceUnchanged = before == (try hash(source))
      report.status = report.samples.count == seconds + 1 ? "completed" : "failed"
      code = report.status == "completed" && report.sourceUnchanged ? 0 : 1
    } catch {
      report.status = "failed"
      report.failure = String(describing: error)
    }
    await session.stop()
    #if DEBUG && os(macOS)
      // The measurement process exits explicitly, bypassing AppKit termination.
      await Task.yield()
      await model.diagnosticLog.finish()
    #endif
    do {
      let encoder = JSONEncoder()
      encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
      try encoder.encode(report).write(to: URL(fileURLWithPath: output), options: .atomic)
    } catch { code = 1 }
    exit(code)
  }
}
