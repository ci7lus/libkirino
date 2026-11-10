// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Darwin
  import Foundation
  import KirinoPlayer
  import OSLog

  struct PlaybackLogError: Encodable, Sendable {
    let code: Int32
    let recoverable: Bool
    let cause: String?
    let origin: String
    let generation: UInt64?
    let nativeStatus, metadataStatus: Int32?
    let inputFailure: InputFailure?
    let openPhase: PlaybackOpenPhase?
    let platformDomain: String?
    let platformCode: Int?
    init(_ diagnostic: PlaybackDiagnostic) {
      code = diagnostic.code
      recoverable = diagnostic.recoverable
      cause = diagnostic.cause.map { String(describing: $0) }
      origin = String(describing: diagnostic.origin)
      generation = diagnostic.context?.generation
      nativeStatus = diagnostic.context?.nativeStatus
      metadataStatus = diagnostic.context?.metadataStatus
      inputFailure = diagnostic.context?.inputFailure
      openPhase = diagnostic.context?.openPhase
      switch diagnostic.context?.platformError {
      case .nsError(let domain, let code):
        platformDomain = Self.boundedDomain(domain)
        platformCode = code
      case .coreVideo(let code):
        platformDomain = "CoreVideo"
        platformCode = Int(code)
      case .osStatus(let code):
        platformDomain = "OSStatus"
        platformCode = Int(code)
      case .httpStatus(let code):
        platformDomain = "HTTP"
        platformCode = Int(code)
      case nil:
        platformDomain = nil
        platformCode = nil
      }
    }
    private static func boundedDomain(_ domain: String) -> String {
      var bytes = Array(domain.utf8.prefix(96))
      while String(bytes: bytes, encoding: .utf8) == nil { bytes.removeLast() }
      return String(bytes: bytes, encoding: .utf8)!
    }
  }

  struct PlaybackLogVideo: Encodable, Sendable {
    let schemaVersion: Int
    let sequence: UInt64
    let trigger: PlaybackVideoDiagnosticTrigger
    let scope: PlaybackVideoDiagnosticScope
    var samples: [PlaybackVideoDiagnosticSample]
    let episode: PlaybackVideoDiagnosticEpisode?
    let overwrittenReports: UInt64
    init(_ value: PlaybackVideoDiagnostic) {
      schemaVersion = value.schemaVersion
      sequence = value.sequence
      trigger = value.trigger
      scope = value.scope
      samples = value.samples
      episode = value.episode
      overwrittenReports = value.overwrittenReports
    }
  }

  struct PlaybackLogRecord: Encodable, Sendable {
    enum Kind: String, Encodable, Sendable { case startup, state, context, error, video, close }
    enum WindowContext: String, Encodable, Sendable { case active, inactive, background }
    let kind: Kind
    var sessionID: UUID? = nil
    var windowID: UUID? = nil
    var build: PlaybackBuildIdentity? = nil
    var state: PlaybackState? = nil
    var context: WindowContext? = nil
    var error: PlaybackLogError? = nil
    var video: PlaybackLogVideo? = nil
    var recoveries: [PlaybackRecoveryState]? = nil
    var wallTime = Date().timeIntervalSince1970
    var uptimeNanoseconds = DispatchTime.now().uptimeNanoseconds

    // The queue accounts owned scalar storage before encoding on its writer.
    var ownedBytes: Int {
      var count = 4096
      if let video {
        guard video.samples.count <= 128 else { return Int.max }
        count += video.samples.count * (MemoryLayout<PlaybackVideoDiagnosticSample>.stride + 1024)
        for sample in video.samples {
          count += sample.normalActivity.utf8.count
          if let output = sample.output {
            count += [
              output.status, output.errorDomain, output.enqueueOutcome, output.displayUnavailable,
            ]
            .compactMap { $0 }.reduce(0) { $0 + $1.utf8.count }
          }
          if let input = sample.input {
            count += input.sourceKind.utf8.count
            count += [input.readMode, input.phase, input.dvrLifecycle]
              .compactMap { $0 }.reduce(0) { $0 + $1.utf8.count }
          }
        }
      }
      count += error?.platformDomain?.utf8.count ?? 0
      if let recoveries {
        guard recoveries.count <= 4 else { return Int.max }
        count += recoveries.count * 4096
      }
      return count
    }
  }

  struct PlaybackLogLoss: Encodable, Sendable {
    var droppedRecords: UInt64 = 0
    var truncatedSamples: UInt64 = 0
  }
  struct PlaybackLogEnvelope: Encodable {
    let schemaVersion = 1
    let record: PlaybackLogRecord
    let loss: PlaybackLogLoss
  }
  enum PlaybackLogOfferResult: Equatable { case accepted, dropped, disabled }

  final class PlaybackDiagnosticLog: @unchecked Sendable {
    static let shared = PlaybackDiagnosticLog(directory: defaultDirectory())
    static func defaultDirectory() -> URL {
      FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask)[0]
        .appending(path: "Logs/KirinoTest/Playback", directoryHint: .isDirectory)
    }
    struct Statistics: Sendable {
      var queuedRecords = 0, queuedBytes = 0, peakQueuedRecords = 0, peakQueuedBytes = 0
      var loss = PlaybackLogLoss()
      var disabled = false
    }
    struct IO: Sendable {
      var beforeWrite: (@Sendable () -> Void)? = nil
      var write: @Sendable (Int32, Data) throws -> Int = { fd, data in
        let count = data.withUnsafeBytes { Darwin.write(fd, $0.baseAddress, $0.count) }
        guard count >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        return count
      }
      var warning: @Sendable () -> Void = {
        Logger(subsystem: "io.github.ci7lus.libkirino.test", category: "PlaybackLog")
          .warning("Playback diagnostic file logging disabled")
      }
    }
    private let directory: URL, io: IO
    private let queue = DispatchQueue(
      label: "io.github.ci7lus.libkirino.test.playback-log", qos: .utility)
    private let lock = NSLock(), idle = DispatchGroup()
    private var pending: [(PlaybackLogRecord, Int)] = []
    private var stats = Statistics(), scheduled = false, closed = false
    // Accessed only by the serial drain. Descriptor lifetime also holds the process lock.
    private var lockFD: Int32 = -1, fileFD: Int32 = -1, fileBytes = 0
    private let fileLimit = 1024 * 1024, lineLimit = 64 * 1024, queueLimit = 256 * 1024
    init(directory: URL, io: IO = .init()) {
      self.directory = directory
      self.io = io
    }
    deinit {
      if fileFD >= 0 { Darwin.close(fileFD) }
      if lockFD >= 0 { Darwin.close(lockFD) }
    }
    var statistics: Statistics { lock.withLock { stats } }

    @discardableResult func offer(_ record: PlaybackLogRecord) -> PlaybackLogOfferResult {
      let bytes = record.ownedBytes
      lock.lock()
      defer { lock.unlock() }
      guard !stats.disabled, !closed else { return .disabled }
      guard bytes <= queueLimit else {
        stats.loss.droppedRecords &+= 1
        return .dropped
      }
      while pending.count >= 4 || stats.queuedBytes + bytes > queueLimit {
        stats.queuedBytes -= pending.removeFirst().1
        stats.loss.droppedRecords &+= 1
      }
      pending.append((record, bytes))
      stats.queuedBytes += bytes
      stats.queuedRecords = pending.count
      stats.peakQueuedRecords = max(stats.peakQueuedRecords, stats.queuedRecords)
      stats.peakQueuedBytes = max(stats.peakQueuedBytes, stats.queuedBytes)
      if !scheduled {
        scheduled = true
        idle.enter()
        queue.async { [self] in drain() }
      }
      return .accepted
    }
    func finish(deadline: Duration = .milliseconds(200)) async {
      lock.withLock { closed = true }
      let components = min(max(deadline, .zero), .milliseconds(200)).components
      let seconds = Double(components.seconds) + Double(components.attoseconds) / 1e18
      await withCheckedContinuation { continuation in
        DispatchQueue.global(qos: .utility).async { [idle] in
          _ = idle.wait(timeout: .now() + seconds)
          continuation.resume()
        }
      }
    }
    private func take() -> PlaybackLogRecord? {
      lock.withLock {
        guard !pending.isEmpty else {
          scheduled = false
          idle.leave()
          return nil
        }
        let (record, bytes) = pending.removeFirst()
        stats.queuedBytes -= bytes
        stats.queuedRecords = pending.count
        return record
      }
    }
    private func drain() {
      while let record = take() {
        do {
          try openIfNeeded()
          var record = record
          let encoder = JSONEncoder()
          encoder.outputFormatting = [.sortedKeys]
          var data: Data
          while true {
            data = try encoder.encode(PlaybackLogEnvelope(record: record, loss: statistics.loss))
            if data.count + 1 <= lineLimit { break }
            guard let count = record.video?.samples.count, count > 1 else {
              lock.withLock { stats.loss.droppedRecords &+= 1 }
              data = Data()
              break
            }
            record.video?.samples.removeFirst()
            lock.withLock { stats.loss.truncatedSamples &+= 1 }
          }
          guard !data.isEmpty else { continue }
          data.append(10)
          if fileBytes + data.count > fileLimit { try rotate() }
          io.beforeWrite?()
          let before = fileBytes
          do {
            let written = try io.write(fileFD, data)
            guard written == data.count else { throw POSIXError(.EIO) }
            fileBytes += written
          } catch {
            _ = ftruncate(fileFD, off_t(before))
            throw error
          }
        } catch { disable() }
      }
    }
    private func disable() {
      let warn = lock.withLock {
        let first = !stats.disabled
        stats.disabled = true
        stats.loss.droppedRecords &+= UInt64(pending.count + 1)
        pending.removeAll()
        stats.queuedRecords = 0
        stats.queuedBytes = 0
        return first
      }
      if fileFD >= 0 {
        Darwin.close(fileFD)
        fileFD = -1
      }
      if warn { io.warning() }
    }
    private func path(_ index: Int) -> String {
      directory.appending(path: "playback-\(index).jsonl").path
    }
    private func openIfNeeded() throws {
      guard fileFD < 0 else { return }
      try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
      if lockFD < 0 {
        lockFD = Darwin.open(
          directory.appending(path: "writer.lock").path, O_CREAT | O_RDWR | O_CLOEXEC, 0o600)
        guard lockFD >= 0, flock(lockFD, LOCK_EX | LOCK_NB) == 0 else {
          throw POSIXError(.EWOULDBLOCK)
        }
      }
      for index in 0..<4 { try repair(index) }
      fileFD = Darwin.open(path(0), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0o600)
      guard fileFD >= 0 else { throw POSIXError(.EIO) }
      var info = stat()
      guard fstat(fileFD, &info) == 0 else { throw POSIXError(.EIO) }
      fileBytes = Int(info.st_size)
    }
    private func repair(_ index: Int) throws {
      let name = path(index)
      guard FileManager.default.fileExists(atPath: name) else { return }
      let fd = Darwin.open(name, O_RDWR | O_CLOEXEC)
      guard fd >= 0 else { throw POSIXError(.EIO) }
      defer { Darwin.close(fd) }
      var info = stat()
      guard fstat(fd, &info) == 0, info.st_size <= fileLimit else { throw POSIXError(.EIO) }
      let size = Int(info.st_size)
      guard size > 0 else { return }
      var data = Data(count: size)
      let read = data.withUnsafeMutableBytes { pread(fd, $0.baseAddress, size, 0) }
      guard read == size else { throw POSIXError(.EIO) }
      if data.last != 10 {
        let end = data.lastIndex(of: 10).map { $0 + 1 } ?? 0
        guard ftruncate(fd, off_t(end)) == 0 else { throw POSIXError(.EIO) }
      }
    }
    private func rotate() throws {
      Darwin.close(fileFD)
      fileFD = -1
      let manager = FileManager.default
      if manager.fileExists(atPath: path(3)) { try manager.removeItem(atPath: path(3)) }
      for index in (0..<3).reversed() where manager.fileExists(atPath: path(index)) {
        try manager.moveItem(atPath: path(index), toPath: path(index + 1))
      }
      fileFD = Darwin.open(path(0), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0o600)
      guard fileFD >= 0 else { throw POSIXError(.EIO) }
      fileBytes = 0
    }
  }
#endif
