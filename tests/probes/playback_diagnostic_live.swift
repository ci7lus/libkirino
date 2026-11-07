// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation
  import KirinoPlayer
  @testable import KirinoTest

  @main struct LiveDiagnosticCheck {
    @MainActor static func main() async throws {
      let root = URL(fileURLWithPath: CommandLine.arguments[2])
      let model = PlayerModel()
      let log = KirinoTest.PlaybackDiagnosticLog(directory: root)
      model.diagnosticLog = log
      let starting = Task { await model.start() }
      let deadline = ContinuousClock.now + .seconds(3)
      while log.statistics.peakQueuedRecords == 0, ContinuousClock.now < deadline {
        await Task.yield()
      }
      precondition(log.statistics.peakQueuedRecords > 0)
      let session = model.session!
      await session.setMuted(true)
      model.live = true
      model.input.text = CommandLine.arguments[1]
      await model.prepare()
      precondition(model.status.isEmpty, model.status)
      let owner = await session.dvrSession
      precondition(owner != nil)
      let before = await session.observation()
      try await Task.sleep(for: .seconds(35))
      let after = await session.observation()
      precondition(
        after.state == .playing && after.videoFrames > before.videoFrames
          && after.audioSamples > before.audioSamples)
      await model.stopPlayback()
      starting.cancel()
      await starting.value
      await log.finish()
      var current = false
      var checkpoint = false
      var stopped = false
      for file in try FileManager.default.contentsOfDirectory(
        at: root, includingPropertiesForKeys: nil)
      where file.pathExtension == "jsonl" {
        for line in try Data(contentsOf: file).split(separator: 10) {
          let envelope = try JSONSerialization.jsonObject(with: Data(line)) as! [String: Any]
          guard let video = (envelope["record"] as? [String: Any])?["video"] as? [String: Any]
          else { continue }
          let trigger = video["trigger"] as! [String: Any]
          checkpoint = checkpoint || trigger["checkpoint"] != nil
          stopped = stopped || trigger["stopped"] != nil
          for sample in video["samples"] as! [[String: Any]] {
            if let input = sample["input"] as? [String: Any],
              input["captureActive"] as? Bool == true,
              input["playbackQueueBytes"] != nil, input["captureQueueBytes"] != nil,
              input["transportBytes"] != nil, input["dvrLifecycle"] != nil
            {
              current = true
            }
          }
        }
      }
      precondition(current && checkpoint && stopped)
      print("PASS paced live DVR diagnostic publication")
    }
  }
#endif
