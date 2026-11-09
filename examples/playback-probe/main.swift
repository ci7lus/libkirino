// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Darwin
import Foundation
import KirinoAppleBridge
import KirinoPlayer
import MachO

struct Options {
  let scenario: String
  let dvrScenario: String?
  let broadcastMode: String
  let gain: Float
  let fixture: URL
  let duration: Double
  let report: URL
  let audible: Bool
  let liveURL: URL?
  let beforePauseDelay: Double
  let minimumVideoHeight: Int?
  let serviceID: UInt16?
  init() throws {
    var values: [String: String] = [:]
    var arguments = Array(CommandLine.arguments.dropFirst())
    while arguments.count >= 2 { values[arguments.removeFirst()] = arguments.removeFirst() }
    guard arguments.isEmpty, let file = values["--fixture"],
      let seconds = values["--duration"].flatMap(Double.init), seconds.isFinite, seconds > 0,
      seconds <= 86400, let output = values["--report"]
    else {
      throw NSError(
        domain: "PlaybackProbe", code: 2,
        userInfo: [
          NSLocalizedDescriptionKey:
            "usage: playback-probe --fixture <path> --duration <active-seconds> --report <path>"
        ])
    }
    fixture = URL(fileURLWithPath: file)
    duration = seconds
    report = URL(fileURLWithPath: output)
    let audio = values["--audio"] ?? "muted"
    guard ["muted", "audible"].contains(audio) else {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    audible = audio == "audible"
    dvrScenario = values["--dvr-scenario"]
    if let dvrScenario,
      ![
        "immediate", "catch-up", "sealed", "sealed-recording", "snapshot-limit", "reader-limit",
        "capture-restart", "source-switch",
      ].contains(dvrScenario)
    {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    scenario = dvrScenario == nil ? values["--scenario"] ?? "playback" : "dvr"
    if let text = values["--minimum-video-height"] {
      guard scenario == "minimum-video-height", let value = Int(text), (1...2160).contains(value)
      else { throw NSError(domain: "PlaybackProbe", code: 2) }
      minimumVideoHeight = value
    } else {
      minimumVideoHeight = nil
    }
    if let text = values["--service-id"] {
      guard scenario == "minimum-video-height", let value = UInt16(text), value > 0
      else { throw NSError(domain: "PlaybackProbe", code: 2) }
      serviceID = value
    } else {
      serviceID = nil
    }
    broadcastMode = values["--broadcast-mode"] ?? "collection"
    guard ["collection", "metadata", "bodies", "isolation", "continuity"].contains(broadcastMode)
    else {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    if let value = values["--gain"], Float(value) == nil {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    gain = values["--gain"].flatMap(Float.init) ?? 1
    guard gain.isFinite, (0...2).contains(gain) else {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    guard
      [
        "playback", "live-pause", "captions", "display-observation", "image-capture",
        "broadcast-data", "broadcast-observation", "dvr", "minimum-video-height",
        "commercial-skip",
      ].contains(
        scenario)
    else {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    if scenario == "live-pause" || scenario == "dvr"
      || (scenario == "captions" && values["--live-url"] != nil)
    {
      guard let address = values["--live-url"], let url = URL(string: address),
        ["http", "https"].contains(url.scheme)
      else { throw NSError(domain: "PlaybackProbe", code: 2) }
      liveURL = url
    } else {
      liveURL = nil
    }
    let delay = values["--before-pause-delay"].flatMap(Double.init) ?? 0.15
    guard delay.isFinite, (0...30).contains(delay) else {
      throw NSError(domain: "PlaybackProbe", code: 2)
    }
    beforePauseDelay = delay
  }
}

struct TimingHistogram: Codable {
  private(set) var bins = [Int](repeating: 0, count: 2001)
  private(set) var samples = 0
  private(set) var outOfRange = 0
  mutating func add(_ milliseconds: Double) {
    guard milliseconds.isFinite else { return }
    if abs(milliseconds) > 1000 { outOfRange += 1 }
    bins[min(2000, max(0, Int(milliseconds.rounded()) + 1000))] += 1
    samples += 1
  }
  var absoluteP95: Int? {
    guard samples > 0 else { return nil }
    var count = bins[1000]
    let target = Int(ceil(Double(samples) * 0.95))
    if count >= target { return 0 }
    for distance in 1...1000 {
      count += bins[1000 - distance] + bins[1000 + distance]
      if count >= target { return distance }
    }
    return 1000
  }
}

struct RuntimeImage: Codable, Equatable {
  let image: String
  let sha256: String
}

private actor ProbeHeaders {
  private var attempt = 0
  func next() -> [String: String] {
    attempt += 1
    return ["X-Kirino-Attempt": String(attempt)]
  }
}

private struct LivePauseReport: Encodable {
  let schema = 1
  let scenario = "live-pause"
  let pid = ProcessInfo.processInfo.processIdentifier
  let sourceSHA256: String
  let audible: Bool
  var status = "failed"
  var failure: String?
  var playing: PlaybackObservation?
  var paused: PlaybackObservation?
  var resumed: PlaybackObservation?
  var pauseRequestedUptime: Double?
  var pauseCompletedUptime: Double?
  var playRequestedUptime: Double?
  var firstNewDisplayUptime: Double?
  var frozenProgramMatchesPresentation = false
  var frozenProgramState = "unobserved"
  var frozenObservations = 0
  var sourceUnchanged = false
  var runtimeStart: [RuntimeImage] = []
  var runtimeEnd: [RuntimeImage] = []
  var runtimeUnchanged = false
}

struct Report: Encodable {
  let schema = 1
  let requestedActiveSeconds: Double
  let sourceSHA256: String
  let os: String
  let processors: Int
  let activeProcessors: Int
  let runtimeStart: [RuntimeImage]
  var runtimeEnd: [RuntimeImage] = []
  var runtimeUnchanged = false
  var sourceUnchanged = false
  var loadAveragePeak = 0.0
  let measurement = "displayed video PTS minus audio-referenced common clock, 1 ms histogram"
  let physicalAudioVideoLatency = "unverified; no camera/audio-loopback measurement"
  let repeatedFiniteSource = true
  let samplePeriodMilliseconds = 10
  let steadyWarmupSeconds = 3
  let activePolicy =
    "visible, advancing audio-clock, queued audio covers clock, identified video within 250 ms"
  var activeSeconds = 0.0
  var elapsedSeconds = 0.0
  var replays = 0
  var informationSamples = 0, receivedPrograms = 0, knownPresentedPrograms = 0,
    unknownPresentedPrograms = 0
  var suppliedVideoFrames = 0
  var suppliedAudioSamples = 0
  var displayedSamples = 0
  var visibleSamples = 0
  var occludedSamples = 0
  var steadySamples = 0
  var missingVideoMetadata = 0
  var uncoveredAudioSamples = 0
  var stalePresentationSamples = 0
  var clockAdvanceSamples = 0
  var pollGaps = 0
  var peakPendingBytes = 0
  var peakRetainedOutputBytes = 0
  var peakResidentBytes: UInt64 = 0
  var residentHistory: [UInt64] = []
  var diagnostics = 0
  var limitsReached = 0
  var histogram = TimingHistogram()
  var absoluteP95Milliseconds: Int?
  var timingStatus = "unverified"
  var status = "running"
  var failure: String?
  var audioOutput = "muted"
  var lastObservation: PlaybackObservation?
  var recentObservations: [PlaybackObservation] = []
}

func sourceHash(_ url: URL) throws -> String {
  let file = try FileHandle(forReadingFrom: url)
  defer { try? file.close() }
  var hash = SHA256()
  while let bytes = try file.read(upToCount: 1024 * 1024), !bytes.isEmpty {
    hash.update(data: bytes)
  }
  return hash.finalize().map { String(format: "%02x", $0) }.joined()
}

func runtimeImages() throws -> [RuntimeImage] {
  let prefixes = [
    "libkirino_", "libKirinoDeinterlace", "libavcodec", "libavformat", "libavfilter",
    "libavutil",
    "libswscale", "libswresample", "libaribcaption", "KirinoAppleBridge",
  ]
  var result = [
    RuntimeImage(
      image: "playback-probe",
      sha256: try sourceHash(URL(fileURLWithPath: CommandLine.arguments[0])))
  ]
  for index in 0..<_dyld_image_count() {
    guard let name = _dyld_get_image_name(index) else { continue }
    let url = URL(fileURLWithPath: String(cString: name))
    guard prefixes.contains(where: { url.lastPathComponent.hasPrefix($0) }) else { continue }
    result.append(RuntimeImage(image: url.lastPathComponent, sha256: try sourceHash(url)))
  }
  return result.sorted { $0.image < $1.image }
}

func residentBytes() -> UInt64? {
  var info = mach_task_basic_info()
  var count = mach_msg_type_number_t(
    MemoryLayout<mach_task_basic_info>.size / MemoryLayout<natural_t>.size)
  let status = withUnsafeMutablePointer(to: &info) {
    $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
      task_info(mach_task_self_, task_flavor_t(MACH_TASK_BASIC_INFO), $0, &count)
    }
  }
  return status == KERN_SUCCESS ? UInt64(info.resident_size) : nil
}

@MainActor final class Probe: NSObject, NSApplicationDelegate, NSWindowDelegate {
  let options: Options
  private var window: NSWindow?
  private var session: PlaybackSession?
  private var task: Task<Void, Never>?
  private var finished = false
  private(set) var exitCode: Int32 = 1
  init(options: Options) { self.options = options }

  func applicationDidFinishLaunching(_ notification: Notification) {
    task = Task { await run() }
  }
  func windowShouldClose(_ sender: NSWindow) -> Bool {
    task?.cancel()
    return false
  }
  func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
    if finished { return .terminateNow }
    task?.cancel()
    return .terminateCancel
  }
  private func save<T: Encodable>(_ report: T) throws {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  }
  private func show(_ session: PlaybackSession) {
    let window = NSWindow(
      contentRect: CGRect(x: 0, y: 0, width: 800, height: 450),
      styleMask: [.titled, .closable, .resizable, .miniaturizable], backing: .buffered,
      defer: false)
    window.isReleasedWhenClosed = false
    window.delegate = self
    let host = NSView(frame: window.contentView!.bounds)
    host.autoresizingMask = [.width, .height]
    host.wantsLayer = true
    host.layer?.backgroundColor = NSColor.black.cgColor
    window.contentView = host
    if let video = session.displayLayer {
      video.frame = host.bounds
      video.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
      video.videoGravity = .resizeAspect
      host.layer?.addSublayer(video)
    }
    let captions = session.captionOverlay
    captions.layout(in: host.bounds)
    captions.layer.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
    host.layer?.addSublayer(captions.layer)
    window.title = "libkirino playback acceptance"
    window.level = .floating
    window.center()
    window.orderFrontRegardless()
    self.window = window
  }
  private func run() async {
    if [
      "captions", "display-observation", "image-capture", "broadcast-data",
      "broadcast-observation", "dvr", "minimum-video-height", "commercial-skip",
    ].contains(
      options.scenario)
    {
      exitCode =
        await runSpecializedScenario(
          options: options,
          show: { session in
            self.show(session)
            return self.window!
          }) ? 0 : 1
      finished = true
      NSApplication.shared.stop(nil)
      if let event = NSEvent.otherEvent(
        with: .applicationDefined, location: .zero, modifierFlags: [], timestamp: 0,
        windowNumber: 0, context: nil, subtype: 0, data1: 0, data2: 0)
      {
        NSApplication.shared.postEvent(event, atStart: false)
      }
      return
    }
    if let liveURL = options.liveURL {
      await runLivePause(liveURL)
      return
    }
    var report: Report?
    let started = ProcessInfo.processInfo.systemUptime
    do {
      var current = Report(
        requestedActiveSeconds: options.duration,
        sourceSHA256: try sourceHash(options.fixture),
        os: ProcessInfo.processInfo.operatingSystemVersionString,
        processors: ProcessInfo.processInfo.processorCount,
        activeProcessors: ProcessInfo.processInfo.activeProcessorCount,
        runtimeStart: try runtimeImages())
      report = current
      let session = await PlaybackSession()
      self.session = session
      current.audioOutput =
        options.audible ? "audible requested; external verification required" : "muted"
      await session.setMuted(!options.audible)
      try await session.setVolume(options.gain)
      _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
      show(session)
      try await session.play()
      var clipStarted = ProcessInfo.processInfo.systemUptime
      var lastPoll = clipStarted
      var lastProgress = clipStarted
      var lastSave = clipStarted
      var lastTrace = clipStarted
      var previous: PlaybackObservation?
      while current.activeSeconds < options.duration {
        try Task.checkCancellation()
        let observation = await session.observation()
        let now = ProcessInfo.processInfo.systemUptime
        let delta = now - lastPoll
        let sameRun = previous?.generation == observation.generation
        current.elapsedSeconds = now - started
        current.suppliedVideoFrames += max(
          0, observation.videoFrames - (sameRun ? previous?.videoFrames ?? 0 : 0))
        current.suppliedAudioSamples += max(
          0, observation.audioSamples - (sameRun ? previous?.audioSamples ?? 0 : 0))
        current.peakPendingBytes = max(
          current.peakPendingBytes, observation.peakPendingBytes)
        current.peakRetainedOutputBytes = max(
          current.peakRetainedOutputBytes, observation.peakRetainedOutputBytes)
        current.diagnostics = observation.diagnostics
        current.limitsReached = observation.limitsReached
        current.lastObservation = observation
        let visible = window?.occlusionState.contains(.visible) == true
        if visible { current.visibleSamples += 1 } else { current.occludedSamples += 1 }
        if now - lastTrace >= 0.1 {
          let input = await session.inputInformation()
          let tracks = await session.trackInformation()
          let services = await session.serviceInformation()
          let program = await session.presentedProgramInformation()
          current.informationSamples += 1
          current.receivedPrograms = max(
            current.receivedPrograms, services.programs.count)
          if program.state == .known {
            current.knownPresentedPrograms += 1
          } else {
            current.unknownPresentedPrograms += 1
          }
          guard [.ts, .mmt].contains(input.format?.inner), tracks.tracks.count > 0 else {
            throw NSError(domain: "PlaybackInformation", code: 1)
          }
          current.recentObservations.append(observation)
          if current.recentObservations.count > 256 {
            current.recentObservations.removeFirst()
          }
          lastTrace = now
        }
        if observation.videoWasDisplayed { current.displayedSamples += 1 }
        let clock =
          observation.position.valid
          ? Double(observation.position.value) / Double(observation.position.timescale)
          : .nan
        let videoNearClock =
          observation.displayedVideoPTS.map {
            $0.valid && abs(Double($0.value) / Double($0.timescale) - clock) <= 0.25
          } ?? false
        if sameRun, let previous, previous.position.valid, observation.state == .playing {
          let before =
            Double(previous.position.value) / Double(previous.position.timescale)
          let advance = clock - before
          if advance > 0, advance < max(0.25, delta * 2), delta <= 0.25,
            observation.videoWasDisplayed, observation.audioCoversClock, videoNearClock,
            visible
          {
            current.activeSeconds += min(delta, advance)
            current.clockAdvanceSamples += 1
            lastProgress = now
          } else if delta > 0.25 {
            current.pollGaps += 1
          }
        }
        if observation.state == .playing, now - clipStarted >= 3, visible {
          current.steadySamples += 1
          if !observation.audioCoversClock { current.uncoveredAudioSamples += 1 }
          if let pts = observation.displayedVideoPTS, pts.valid {
            let video = Double(pts.value) / Double(pts.timescale)
            if observation.displayedWorkerGeneration != observation.generation
              || observation.displayedNativeEpoch != observation.nativeEpoch
            {
              current.stalePresentationSamples += 1
            }
            if observation.audioCoversClock {
              current.histogram.add((video - clock) * 1000)
            }
          } else {
            current.missingVideoMetadata += 1
          }
        }
        previous = observation
        lastPoll = now
        if observation.state == .failed {
          throw NSError(
            domain: "PlaybackProbe", code: 1,
            userInfo: [NSLocalizedDescriptionKey: "playback failed"])
        }
        // The session's default pending and retained byte totals: two 8K image
        // envelopes per pending lane and three per retained lane, audio and
        // video. The shared native video total bounds them all.
        let image = Int(kirino_video_default_limits().max_image_bytes)
        if observation.limitsReached > 0 || observation.peakPendingBytes > 4 * image
          || observation.peakRetainedOutputBytes > 6 * image
        {
          throw NSError(
            domain: "PlaybackProbe", code: 1,
            userInfo: [NSLocalizedDescriptionKey: "resource bound reached"])
        }
        if observation.state == .ended {
          current.replays += 1
          _ = try await session.prepare(PlaybackSourceContext(.file(options.fixture)))
          try await session.play()
          clipStarted = ProcessInfo.processInfo.systemUptime
          lastPoll = clipStarted
          lastProgress = clipStarted
          previous = nil
        }
        if (visible && now - lastProgress > 15)
          || current.elapsedSeconds > options.duration * 1.3 + 300
        {
          throw NSError(
            domain: "PlaybackProbe", code: 1,
            userInfo: [NSLocalizedDescriptionKey: "active playback stopped advancing"])
        }
        if now - lastSave >= 10 {
          var load = 0.0
          if getloadavg(&load, 1) == 1 {
            current.loadAveragePeak = max(current.loadAveragePeak, load)
          }
          if let bytes = residentBytes() {
            current.peakResidentBytes = max(current.peakResidentBytes, bytes)
            current.residentHistory.append(bytes)
            if current.residentHistory.count > 512 {
              current.residentHistory.removeFirst()
            }
          }
          current.absoluteP95Milliseconds = current.histogram.absoluteP95
          try save(current)
          report = current
          window?.title = String(
            format: "libkirino %.0f / %.0f active seconds", current.activeSeconds,
            options.duration)
          lastSave = now
        }
        report = current
        try await Task.sleep(for: .milliseconds(10))
      }
      await session.pause()
      current.absoluteP95Milliseconds = current.histogram.absoluteP95
      current.runtimeEnd = try runtimeImages()
      current.runtimeUnchanged = current.runtimeStart == current.runtimeEnd
      current.sourceUnchanged = try sourceHash(options.fixture) == current.sourceSHA256
      if current.histogram.samples >= 100
        && Double(current.histogram.samples) / Double(max(1, current.steadySamples)) >= 0.9
      {
        current.timingStatus =
          (current.absoluteP95Milliseconds ?? 1001) <= 40 ? "pass" : "fail"
      }
      current.status =
        current.timingStatus == "pass" && current.stalePresentationSamples == 0
          && current.suppliedVideoFrames > 0
          && current.suppliedAudioSamples > 0 ? "completed" : "failed"
      if current.timingStatus == "fail" {
        current.status = "failed"
        current.failure = "displayed video to audio-clock p95 exceeds 40 ms"
      }
      if !current.runtimeUnchanged || !current.sourceUnchanged {
        current.status = "failed"
        current.failure = "source or runtime artifact changed during the run"
      }
      if let bytes = residentBytes() {
        current.peakResidentBytes = max(current.peakResidentBytes, bytes)
      }
      report = current
      exitCode = current.status == "completed" ? 0 : 1
    } catch {
      report?.status = "failed"
      report?.failure = String(describing: error)
    }
    await session?.stop()
    if let report {
      do { try save(report) } catch {
        fputs("report write failed\n", stderr)
        exitCode = 1
      }
    } else {
      fputs("probe initialization failed\n", stderr)
    }
    finished = true
    NSApplication.shared.stop(nil)
    if let event = NSEvent.otherEvent(
      with: .applicationDefined, location: .zero, modifierFlags: [], timestamp: 0,
      windowNumber: 0,
      context: nil, subtype: 0, data1: 0, data2: 0)
    {
      NSApplication.shared.postEvent(event, atStart: false)
    }
  }

  private func runLivePause(_ url: URL) async {
    var report = LivePauseReport(
      sourceSHA256: (try? sourceHash(options.fixture)) ?? "unavailable",
      audible: options.audible)
    let session = await PlaybackSession()
    do {
      report.runtimeStart = try runtimeImages()
      show(session)
      await session.setMuted(!options.audible)
      let headers = ProbeHeaders()
      let original = try await session.prepare(
        PlaybackSourceContext(
          .http(
            HTTPRequest(
              url: url, kind: .live,
              headers: { await headers.next() }))))
      try await session.play()
      let deadline = ContinuousClock.now + .seconds(5)
      while ContinuousClock.now < deadline {
        let observation = await session.observation()
        if observation.displayedVideoPTS != nil, observation.audioCoversClock {
          report.playing = observation
          break
        }
        try await Task.sleep(for: .milliseconds(10))
      }
      guard report.playing != nil else { throw NSError(domain: "live-display", code: 1) }
      FileHandle.standardOutput.write(Data("LIVE_CAPTURE_READY\n".utf8))
      try await Task.sleep(for: .seconds(options.beforePauseDelay))
      report.pauseRequestedUptime = ProcessInfo.processInfo.systemUptime
      await session.pause()
      report.pauseCompletedUptime = ProcessInfo.processInfo.systemUptime
      let paused = await session.observation()
      report.paused = paused
      let frozenProgram = await session.presentedProgramInformation()
      let frozenPresentation = await session.presentationInformation()
      report.frozenProgramMatchesPresentation =
        frozenProgram.identity == frozenPresentation.identity
        && frozenProgram.identity != nil
      report.frozenProgramState = String(describing: frozenProgram.state)
      guard report.frozenProgramMatchesPresentation else {
        throw NSError(domain: "FrozenProgramInformation", code: 1)
      }
      guard paused.state == .paused, paused.activeWorkers == 0, paused.pendingMediaBytes == 0,
        paused.retainedAudioBytes == 0, paused.presentationFrozen,
        paused.displayedVideoPTS != nil
      else { throw NSError(domain: "live-pause", code: 1) }
      let holdUntil = ContinuousClock.now + .seconds(options.duration)
      while ContinuousClock.now < holdUntil {
        let observation = await session.observation()
        guard observation.presentationFrozen,
          observation.displayedVideoPTS == paused.displayedVideoPTS,
          observation.displayedSourceID == paused.displayedSourceID,
          observation.activeWorkers == 0, observation.pendingMediaBytes == 0
        else { throw NSError(domain: "live-hold", code: 1) }
        report.frozenObservations += 1
        try await Task.sleep(for: .milliseconds(20))
      }
      report.playRequestedUptime = ProcessInfo.processInfo.systemUptime
      try await session.play()
      let resumedUntil = ContinuousClock.now + .seconds(5)
      while ContinuousClock.now < resumedUntil {
        let observation = await session.observation()
        if !observation.presentationFrozen, observation.displayedVideoPTS != nil,
          observation.displayedSourceID != original.sourceID, observation.audioCoversClock
        {
          report.resumed = observation
          report.firstNewDisplayUptime = ProcessInfo.processInfo.systemUptime
          break
        }
        try await Task.sleep(for: .milliseconds(10))
      }
      guard report.resumed != nil else { throw NSError(domain: "live-resume", code: 1) }
      try await Task.sleep(for: .milliseconds(250))
      report.sourceUnchanged = try sourceHash(options.fixture) == report.sourceSHA256
      report.runtimeEnd = try runtimeImages()
      report.runtimeUnchanged = report.runtimeStart == report.runtimeEnd
      guard report.sourceUnchanged else { throw NSError(domain: "live-source", code: 1) }
      guard report.runtimeUnchanged else { throw NSError(domain: "live-runtime", code: 1) }
      report.status = "passed"
      exitCode = 0
    } catch { report.failure = String(describing: error) }
    await session.stop()
    do { try save(report) } catch { exitCode = 1 }
    finished = true
    NSApplication.shared.stop(nil)
    if let event = NSEvent.otherEvent(
      with: .applicationDefined, location: .zero, modifierFlags: [],
      timestamp: 0, windowNumber: 0, context: nil, subtype: 0, data1: 0, data2: 0)
    {
      NSApplication.shared.postEvent(event, atStart: false)
    }
  }
}

do {
  let options = try Options()
  let app = NSApplication.shared
  let probe = Probe(options: options)
  app.setActivationPolicy(.accessory)
  app.delegate = probe
  app.run()
  exit(probe.exitCode)
} catch {
  fputs("\(error)\n", stderr)
  exit(2)
}
