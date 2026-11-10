// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Darwin
  import Foundation
  @testable import KirinoPlayer
  @testable import KirinoTest

  @main struct DiagnosticWriterCheck {
    static func lines(_ root: URL) throws -> [[String: Any]] {
      try (0..<4).flatMap { index -> [[String: Any]] in
        let file = root.appending(path: "playback-\(index).jsonl")
        guard FileManager.default.fileExists(atPath: file.path) else { return [] }
        let data = try Data(contentsOf: file)
        precondition(data.count <= 1024 * 1024 && (data.isEmpty || data.last == 10))
        return try data.split(separator: 10).map {
          precondition($0.count < 64 * 1024)
          return try JSONSerialization.jsonObject(with: Data($0)) as! [String: Any]
        }
      }
    }
    static func record(sequence: UInt64 = 1, samples: Int = 32, textBytes: Int = 1024)
      -> PlaybackLogRecord
    {
      var sample = PlaybackVideoDiagnosticSample(uptimeNanoseconds: 1_000_000_000)
      sample.normalActivity = String(repeating: "a", count: textBytes)
      var native = PlaybackVideoWorkerSnapshot(observedAt: 1_000_000_000)
      native.producedVideo = sequence
      sample.worker = native
      let report = PlaybackVideoDiagnostic(
        schemaVersion: 1, sequence: sequence,
        trigger: .suspected(.normalOutputNotAccepting), scope: .init(),
        samples: Array(repeating: sample, count: samples), episode: nil)
      return .init(kind: .video, sessionID: UUID(), windowID: UUID(), video: .init(report))
    }
    @MainActor static func normalLaunch(_ directory: URL) async throws {
      let model = PlayerModel()
      let logger = KirinoTest.PlaybackDiagnosticLog(directory: directory)
      model.diagnosticLog = logger
      let starting = Task { await model.start() }
      let deadline = ContinuousClock.now + .seconds(3)
      var started = false
      while !started, ContinuousClock.now < deadline {
        if let data = try? Data(contentsOf: directory.appending(path: "playback-0.jsonl")),
          data.last == 10
        {
          let before = try lines(directory)
          started = before.contains {
            ($0["record"] as? [String: Any])?["kind"] as? String == "startup"
          }
        }
        if !started { try await Task.sleep(for: .milliseconds(10)) }
      }
      precondition(started)
      let state = await model.session?.state
      precondition(state == .idle)
      model.input.text = CommandLine.arguments[2]
      await model.prepare()
      precondition(model.status.isEmpty, model.status)
      await model.stopPlayback()
      starting.cancel()
      await starting.value
      await logger.finish()
      let after = try lines(directory)
      precondition(
        after.contains { ($0["record"] as? [String: Any])?["kind"] as? String == "state" })
      precondition(
        after.contains {
          let video = ($0["record"] as? [String: Any])?["video"] as? [String: Any]
          return (video?["trigger"] as? [String: Any])?["stopped"] != nil
        })
      let missing = PlaybackBuildIdentity.load(
        bundle: Bundle(path: "/missing.bundle") ?? Bundle.main)
      precondition(missing.inputs == nil)
      precondition(!missing.images.isEmpty)
      let identityData = try JSONEncoder().encode(missing)
      precondition(!identityData.isEmpty)
    }

    static func main() async throws {
      let root = URL(fileURLWithPath: CommandLine.arguments[1])
      if CommandLine.arguments.contains("--hold-lock") {
        let fd = Darwin.open(root.appending(path: "writer.lock").path, O_CREAT | O_RDWR, 0o600)
        precondition(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0)
        print("locked")
        fflush(stdout)
        sleep(10)
        Darwin.close(fd)
        return
      }
      try await normalLaunch(root.appending(path: "normal"))
      let manager = FileManager.default
      let slow = root.appending(path: "slow")
      let entered = DispatchSemaphore(value: 0)
      let release = DispatchSemaphore(value: 0)
      let log = KirinoTest.PlaybackDiagnosticLog(
        directory: slow,
        io: .init(beforeWrite: {
          entered.signal()
          _ = release.wait(timeout: .now() + 5)
        }))
      _ = log.offer(record(sequence: 0))
      precondition(entered.wait(timeout: .now() + 5) == .success)
      for sequence in 1...100 { _ = log.offer(record(sequence: UInt64(sequence))) }
      let stats = log.statistics
      precondition(stats.queuedRecords <= 4 && stats.queuedBytes <= 256 * 1024)
      precondition(stats.loss.droppedRecords > 0)
      for _ in 0..<5 { release.signal() }
      await log.finish()
      let records = try lines(slow)
      let sequences = records.compactMap {
        ($0["record"] as? [String: Any])?["video"] as? [String: Any]
      }
      .compactMap { $0["sequence"] as? Int }
      precondition(sequences.last == 100)
      precondition(
        records.contains { (($0["loss"] as? [String: Any])?["droppedRecords"] as? Int ?? 0) > 0 })

      let privacy = root.appending(path: "privacy")
      let privateLog = KirinoTest.PlaybackDiagnosticLog(directory: privacy)
      let secret = "URL_PATH_HEADER_PROGRAM_CAPTION_SECRET"
      let diagnostic = PlaybackDiagnostic(
        code: -1, recoverable: false, cause: .unnamedLimit,
        origin: .outputVideo,
        context: .init(
          generation: 1,
          platformError: .nsError(domain: String(repeating: "あ", count: 100), code: -2),
          inputFailure: .invalidRequest, openPhase: .analysisSeed))
      let surroundingError = NSError(
        domain: "NSCocoaErrorDomain", code: 1,
        userInfo: [NSLocalizedDescriptionKey: secret, NSFilePathErrorKey: secret])
      precondition(surroundingError.userInfo.count == 2)
      let queue = PlaybackInputQueueState(
        observedAt: 1, bytes: 4096, capacity: 4096,
        peakBytes: 4096, position: 0, lastReadAt: nil, failure: .readerFellBehind,
        failedWriteBytes: 4096)
      let recovery = PlaybackRecoveryState(
        observedAt: 2, generation: 1, epoch: 1, videoRevision: 0,
        input: queue, output: nil, worker: nil, pendingMediaBytes: 0, retainedOutputBytes: 0)
      _ = privateLog.offer(.init(kind: .error, error: .init(diagnostic), recoveries: [recovery]))
      precondition(privateLog.offer(record(samples: 129)) == .dropped)
      await privateLog.finish()
      let privacyData = try Data(contentsOf: privacy.appending(path: "playback-0.jsonl"))
      precondition(!String(decoding: privacyData, as: UTF8.self).contains(secret))
      let privacyLines = try lines(privacy)
      let encodedError = (privacyLines[0]["record"] as! [String: Any])["error"] as! [String: Any]
      precondition((encodedError["platformDomain"] as! String).utf8.count <= 96)
      precondition(encodedError["cause"] as? String == "unnamedLimit")
      precondition(encodedError["inputFailure"] as? String == "invalidRequest")
      precondition(encodedError["openPhase"] as? String == "analysisSeed")
      let encodedRecoveries =
        (privacyLines[0]["record"] as! [String: Any])["recoveries"] as! [[String: Any]]
      let encodedQueue = encodedRecoveries[0]["input"] as! [String: Any]
      precondition(encodedQueue["failedWriteBytes"] as? Int == 4096)
      precondition(encodedQueue["failure"] as? String == "readerFellBehind")

      let rotate = root.appending(path: "rotation")
      try manager.createDirectory(at: rotate, withIntermediateDirectories: true)
      let padding = Data(("{\"padding\":\"" + String(repeating: "x", count: 60000) + "\"}\n").utf8)
      for index in 0..<4 {
        var data = Data()
        for _ in 0..<17 { data.append(padding) }
        if index == 0 { data.append(Data("incomplete".utf8)) }
        try data.write(to: rotate.appending(path: "playback-\(index).jsonl"))
      }
      var rotating: KirinoTest.PlaybackDiagnosticLog? = KirinoTest.PlaybackDiagnosticLog(
        directory: rotate)
      _ = rotating!.offer(record(textBytes: 1800))
      await rotating!.finish()
      rotating = nil
      var rotated = try lines(rotate)
      precondition(rotated.contains { $0["record"] != nil })
      precondition(
        rotated.contains { (($0["loss"] as? [String: Any])?["truncatedSamples"] as? Int ?? 0) > 0 })
      // Restart appends under a new process-lock owner and preserves complete lines.
      let restarted = KirinoTest.PlaybackDiagnosticLog(directory: rotate)
      _ = restarted.offer(.init(kind: .close))
      await restarted.finish()
      rotated = try lines(rotate)
      precondition(
        rotated.contains { ($0["record"] as? [String: Any])?["kind"] as? String == "close" })

      for short in [false, true] {
        let warnings = NSLockCounter()
        let target = root.appending(path: short ? "short" : "full")
        let failing = KirinoTest.PlaybackDiagnosticLog(
          directory: target,
          io: .init(
            write: { fd, data in
              if short { return data.withUnsafeBytes { Darwin.write(fd, $0.baseAddress, 7) } }
              throw POSIXError(.ENOSPC)
            }, warning: { warnings.increment() }))
        _ = failing.offer(.init(kind: .state, state: .playing))
        await failing.finish()
        precondition(failing.statistics.disabled && warnings.value == 1)
        precondition(failing.offer(.init(kind: .close)) == .disabled)
        let repaired = try lines(target)
        precondition(repaired.isEmpty)
      }
      let notDirectory = root.appending(path: "not-a-directory")
      try Data().write(to: notDirectory)
      let denied = KirinoTest.PlaybackDiagnosticLog(directory: notDirectory, io: .init(warning: {}))
      _ = denied.offer(.init(kind: .startup))
      await denied.finish()
      precondition(denied.statistics.disabled)

      let locked = root.appending(path: "locked")
      try manager.createDirectory(at: locked, withIntermediateDirectories: true)
      let child = Process()
      let pipe = Pipe()
      child.executableURL = URL(fileURLWithPath: CommandLine.arguments[0])
      child.arguments = [locked.path, "--hold-lock"]
      child.standardOutput = pipe
      try child.run()
      precondition(pipe.fileHandleForReading.availableData.starts(with: Data("locked".utf8)))
      defer {
        child.terminate()
        child.waitUntilExit()
      }
      let contended = KirinoTest.PlaybackDiagnosticLog(directory: locked, io: .init(warning: {}))
      _ = contended.offer(.init(kind: .startup))
      await contended.finish()
      precondition(contended.statistics.disabled)
      precondition(!manager.fileExists(atPath: locked.appending(path: "playback-0.jsonl").path))

      let gate = DispatchSemaphore(value: 0)
      let blocked = KirinoTest.PlaybackDiagnosticLog(
        directory: root.appending(path: "blocked"),
        io: .init(beforeWrite: { _ = gate.wait(timeout: .now() + 5) }))
      _ = blocked.offer(.init(kind: .state))
      let before = ContinuousClock.now
      await blocked.finish(deadline: .seconds(20))
      precondition(ContinuousClock.now - before < .milliseconds(400))
      gate.signal()
      print("PASS bounded rotating diagnostic writer")
    }
  }
  final class NSLockCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var count = 0
    var value: Int { lock.withLock { count } }
    func increment() { lock.withLock { count += 1 } }
  }
#endif
