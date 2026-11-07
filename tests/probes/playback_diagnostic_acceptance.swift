// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import CoreMedia
  import Foundation
  @testable import KirinoPlayer
  @testable import KirinoTest

  @main struct DiagnosticAcceptance {
    static func main() async throws {
      let root = URL(fileURLWithPath: CommandLine.arguments[1])
      let stages: [PlaybackVideoStallStage] = [
        .workerProgressUnavailable, .videoProductionNotAdvancing,
        .lateVideoDiscard, .normalOutputNotAccepting, .outputObservationUnavailable,
      ]
      for stage in stages {
        let directory = root.appending(path: stage.rawValue)
        let log = KirinoTest.PlaybackDiagnosticLog(directory: directory)
        let backend = await OutputActor.run {
          let b = FakeOutput()
          b.autoComplete = true
          return b
        }
        let output = await AppleOutput(backend: backend)
        let worker = FakeMediaWorker()
        let session = PlaybackSession(output: output, workerFactory: { worker })
        await session.useManualVideoDiagnosticTicks()
        let stream = await session.videoDiagnostics()
        let consumer = Task {
          for await value in stream {
            log.offer(.init(kind: .video, video: .init(value)))
            if value.trigger == .stopped { return }
          }
        }
        _ = try await session.prepare(
          PlaybackSourceContext(.file(URL(fileURLWithPath: "/controlled-fixture"))))
        let generation = await session.generation
        _ = await session.receive(
          .media(
            OwnedMedia(
              sample: try SyntheticSamples.video(), kind: .video,
              trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288),
            generation: generation))
        _ = await session.receive(
          .media(
            OwnedMedia(
              sample: try SyntheticSamples.audio(frames: 96000), kind: .audio,
              trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 384000),
            generation: generation))
        try await session.play()
        let base = diagnosticUptime()
        if stage == .outputObservationUnavailable {
          await OutputActor.run { backend.diagnosticObservedAt = base }
        }
        for t in 0...8 {
          if t > 0 { try await Task.sleep(for: .seconds(1)) }
          let time = CMTime(value: Int64(t), timescale: 1)
          await OutputActor.run { backend.currentTime = time }
          if t > 0 {
            _ = await session.receive(
              .media(
                OwnedMedia(
                  sample: try SyntheticSamples.audio(at: time, frames: 96000),
                  kind: .audio, trackID: .fixture(101), nativeEpoch: 0, formatID: 1, bytes: 384000),
                generation: generation))
            if stage == .lateVideoDiscard {
              _ = await session.receive(
                .media(
                  OwnedMedia(
                    sample: try SyntheticSamples.video(
                      at: CMTime(value: Int64(t - 1), timescale: 1)),
                    kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288),
                  generation: generation))
            }
          }
          let scope = await session.videoDiagnosticScope
          let now = diagnosticUptime()
          if stage != .workerProgressUnavailable {
            var value = WorkerDiagnosticSnapshot(observedAt: now)
            value.generation = generation
            value.nativeEpoch = 0
            value.producedVideo = stage == .videoProductionNotAdvancing ? 0 : UInt64(t)
            worker.diagnosticMailbox.publish(value)
          }
          await OutputActor.run {
            var value = backend.diagnosticSnapshot()
            value.observedAt = stage == .outputObservationUnavailable ? base : now
            value.epoch = scope.epoch
            value.videoRevision = scope.videoRevision
            output.diagnosticMailbox.publish(value)
          }
          await session.videoDiagnosticTick(at: now)
        }
        if stage != .outputObservationUnavailable {
          _ = await session.receive(
            .media(
              OwnedMedia(
                sample: try SyntheticSamples.video(at: CMTime(value: 81, timescale: 10)),
                kind: .video, trackID: .fixture(100), nativeEpoch: 0, formatID: 1, bytes: 12288),
              generation: generation))
          await session.videoDiagnosticTick(at: diagnosticUptime())
        }
        await session.stop()
        await consumer.value
        await log.finish()
        var reports: [PlaybackVideoDiagnostic] = []
        for index in 0..<4 {
          let file = directory.appending(path: "playback-\(index).jsonl")
          guard let data = try? Data(contentsOf: file) else { continue }
          for line in data.split(separator: 10) {
            let envelope = try JSONSerialization.jsonObject(with: Data(line)) as! [String: Any]
            let video = (envelope["record"] as! [String: Any])["video"]!
            reports.append(
              try JSONDecoder().decode(
                PlaybackVideoDiagnostic.self,
                from: JSONSerialization.data(withJSONObject: video)))
          }
        }
        precondition(
          reports.contains { $0.trigger == .suspected(stage) },
          "missing \(stage): \(reports.map(\.trigger)); \(reports.flatMap(\.samples).map { "t=\($0.uptimeNanoseconds) e=\($0.eligibility) audio=\($0.audioSamples) accepted=\($0.acceptedVideo) produced=\(String(describing: $0.worker?.producedVideo)) clock=\(String(describing: $0.clockSeconds))" })"
        )
        precondition(reports.last?.trigger == .stopped)
        precondition(
          reports.allSatisfy { $0.scope == reports.first?.scope && $0.samples.count <= 32 })
        if stage == .outputObservationUnavailable {
          precondition(reports.last?.episode != nil)
        } else {
          precondition(reports.contains { $0.trigger == .resolved(.progressResumed) })
        }
        print("PASS persisted \(stage.rawValue)")
      }
    }
  }
#endif
