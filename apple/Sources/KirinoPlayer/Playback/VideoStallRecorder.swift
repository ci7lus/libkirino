// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  enum VideoDiagnosticBoundary { case stopped, failed, sourceReplaced, liveRecovery }

  struct VideoStallRecorder {
    private(set) var history: [PlaybackVideoDiagnosticSample] = []
    private var candidate: (stage: PlaybackVideoStallStage, since: UInt64)?
    private var episode: PlaybackVideoDiagnosticEpisode?
    private var checkpointAt: UInt64?
    private var sequence: UInt64 = 0
    private let second: UInt64 = 1_000_000_000

    mutating func sample(_ value: PlaybackVideoDiagnosticSample) -> [PlaybackVideoDiagnostic] {
      var reports: [PlaybackVideoDiagnostic] = []
      var previous = history.last
      if let old = previous {
        let changed = old.scope != value.scope
        let workerReset =
          value.worker.flatMap { current in
            old.worker.map { current.producedVideo < $0.producedVideo }
          } ?? false
        let reset =
          value.uptimeNanoseconds < old.uptimeNanoseconds
          || value.acceptedVideo < old.acceptedVideo || value.audioSamples < old.audioSamples
          || workerReset
        if changed || reset {
          if episode != nil {
            reports.append(report(.resolved(changed ? .scopeChanged : .comparisonReset)))
          }
          history.removeAll(keepingCapacity: true)
          candidate = nil
          episode = nil
          checkpointAt = nil
          previous = nil
        }
      }
      history.append(value)
      if history.count > 32 { history.removeFirst() }
      if checkpointAt == nil { checkpointAt = value.uptimeNanoseconds }
      if value.eligibility != .eligible {
        if episode != nil {
          reports.append(report(.resolved(.becameIneligible(value.eligibility))))
        }
        episode = nil
        candidate = nil
      } else if let previous, previous.eligibility == .eligible {
        let stage = classify(value, after: previous)
        if let stage {
          if episode != nil {
            episode?.latestStage = stage
          } else {
            if candidate?.stage != stage { candidate = (stage, value.uptimeNanoseconds) }
            let direct = stage == .outputObservationUnavailable
            if direct || value.uptimeNanoseconds - candidate!.since >= 3 * second {
              episode = .init(firstStage: stage, latestStage: stage, startedAt: candidate!.since)
              reports.append(report(.suspected(stage)))
              candidate = nil
            }
          }
        } else if value.acceptedVideo > previous.acceptedVideo {
          if episode != nil { reports.append(report(.resolved(.progressResumed))) }
          episode = nil
          candidate = nil
        } else {
          candidate = nil
        }
      }
      if let last = checkpointAt, value.uptimeNanoseconds >= last,
        value.uptimeNanoseconds - last >= 30 * second
      {
        reports.append(report(.checkpoint, latestOnly: true))
        checkpointAt = value.uptimeNanoseconds
      }
      return reports
    }

    private func classify(
      _ value: PlaybackVideoDiagnosticSample,
      after previous: PlaybackVideoDiagnosticSample
    ) -> PlaybackVideoStallStage? {
      let now = value.uptimeNanoseconds
      func age(_ stamp: UInt64?) -> UInt64? {
        guard let stamp, now >= stamp else { return nil }
        return now - stamp
      }
      if let duration = age(value.outputOperationStartedAt), duration >= 3 * second {
        return .outputObservationUnavailable
      }
      if let duration = age(value.output?.observedAt), duration >= 3 * second {
        return .outputObservationUnavailable
      }
      guard value.acceptedVideo == previous.acceptedVideo,
        value.audioSamples > previous.audioSamples,
        let clock = value.clockSeconds, let before = previous.clockSeconds,
        clock > before, let clockAge = age(value.clockObservedAt), clockAge <= 2 * second
      else { return nil }
      guard let worker = value.worker, let workerAge = age(worker.observedAt),
        workerAge <= 2 * second
      else { return .workerProgressUnavailable }
      guard let oldWorker = previous.worker else { return nil }
      if worker.producedVideo == oldWorker.producedVideo { return .videoProductionNotAdvancing }
      if value.droppedVideo > previous.droppedVideo,
        let end = value.pendingVideoEnd, end <= clock
      {
        return .lateVideoDiscard
      }
      return .normalOutputNotAccepting
    }

    mutating func finish(_ boundary: VideoDiagnosticBoundary, at uptime: UInt64)
      -> PlaybackVideoDiagnostic?
    {
      guard !history.isEmpty else { return nil }
      if uptime >= history[history.count - 1].uptimeNanoseconds {
        history[history.count - 1].uptimeNanoseconds = uptime
      }
      let trigger: PlaybackVideoDiagnosticTrigger
      switch boundary {
      case .stopped: trigger = .stopped
      case .failed: trigger = .failed
      case .sourceReplaced: trigger = .sourceReplaced
      case .liveRecovery: trigger = .liveRecovery
      }
      let result = report(trigger)
      history.removeAll(keepingCapacity: true)
      candidate = nil
      episode = nil
      checkpointAt = nil
      return result
    }

    private mutating func report(
      _ trigger: PlaybackVideoDiagnosticTrigger,
      latestOnly: Bool = false
    ) -> PlaybackVideoDiagnostic {
      sequence &+= 1
      return .init(
        schemaVersion: 1, sequence: sequence, trigger: trigger,
        scope: history.last!.scope, samples: latestOnly ? [history.last!] : history,
        episode: episode)
    }
  }
#endif
