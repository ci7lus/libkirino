// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Foundation

#if KIRINO_INTERNAL_CAPTION_PROBE
  @testable import KirinoPlayer
#else
  import KirinoPlayer
#endif

private struct CaptionProbeReport: Encodable {
  let schema = 1
  let scenario = "captions"
  let pid = ProcessInfo.processInfo.processIdentifier
  let requestedActiveSeconds: Double
  let input: String
  let gain: Float
  let audible: Bool
  var status = "running", failure: String?
  var elapsedSeconds = 0.0, activeSeconds = 0.0
  var replays = 0, displayedSamples = 0, visibleSamples = 0, occludedSamples = 0
  var audioSamples = 0, videoFrames = 0, staleAppliedSamples = 0, limits = 0
  var captionAvailable = 0, superimposeAvailable = 0, hiddenSamples = 0
  var failedPlaneSamples = 0
  var tagZeroSamples = 0, tagOneSamples = 0, incompleteTextSamples = 0, absentSamples = 0
  var normal4KSamples = 0, normalFillSamples = 0, fontRevisionSamples = 0
  var imageJobs = 0, retainedAfterReset = false
  var imageJobsLeaveCurrentUnchanged = false
  var notifications = 0
  var actions: [String] = []
  var peaks: [String: Int] = [:]
  var sourceSHA256 = "", sourceUnchanged = false
  var runtimeStart: [RuntimeImage] = [], runtimeEnd: [RuntimeImage] = []
  var runtimeUnchanged = false
  var lastObservation: PlaybackObservation?
  var imageEvidence: [String: String] = [:]
}
private actor CaptionProbeNotices {
  var count = 0
  func changed() { count += 1 }
}
private func captionPixels(_ image: CaptionImage) -> String {
  var hash = SHA256()
  for region in image.regions {
    if let bytes = region.image.dataProvider?.data { hash.update(data: bytes as Data) }
  }
  return hash.finalize().map { String(format: "%02x", $0) }.joined()
}
private func captionProbeError(_ reason: String) -> NSError {
  NSError(domain: "CaptionProbe", code: 1, userInfo: [NSLocalizedDescriptionKey: reason])
}
@MainActor func runCaptionProbe(options: Options, show: (PlaybackSession) -> NSWindow) async -> Bool
{
  var report = CaptionProbeReport(
    requestedActiveSeconds: options.duration,
    input: options.liveURL == nil ? "repeated-finite" : "continuous-live", gain: options.gain,
    audible: options.audible)
  let session = await PlaybackSession()
  let notices = CaptionProbeNotices()
  let observer = Task {
    let updates = try await session.observeInformation([.caption(.normal)])
    defer { Task { await updates.cancel() } }
    for try await _ in updates { await notices.changed() }
  }
  defer { observer.cancel() }
  func save() throws {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(), withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  }
  var retained: AppliedCaptionSnapshot?
  var retainedFonts = CaptionFontSettings()
  var retainedHash: String?
  var retainedHD: CaptionImage?
  var fonts = CaptionFontSettings()
  var lastGeneration: UInt64?
  var lastAudio = 0
  var lastVideo = 0
  let started = ProcessInfo.processInfo.systemUptime
  var previousTime = Double.nan
  var previousPoll = started
  var lastProgress = started
  var lastSave = started
  do {
    report.sourceSHA256 = try sourceHash(options.fixture)
    report.runtimeStart = try runtimeImages()
    await session.setMuted(!options.audible)
    try await session.setVolume(options.gain)
    let source: PlaybackSource =
      options.liveURL.map { .http(HTTPRequest(url: $0, kind: .live)) }
      ?? .file(options.fixture)
    _ = try await session.prepare(PlaybackSourceContext(source))
    let window = show(session)
    if options.liveURL != nil {
      window.setFrameOrigin(CGPoint(x: 20, y: 60))
    } else {
      window.setFrameOrigin(CGPoint(x: 400, y: 400))
    }
    let fit = try CaptionGeometry.forDisplay(
      pointSize: CGSize(width: 1920, height: 1080), backingScale: 2,
      videoSize: CGSize(width: 720, height: 480), sarNumerator: 8, sarDenominator: 9)
    try await session.setCaptionResolution(.fixed(fit))
    try await session.play()
    while report.activeSeconds < options.duration {
      try Task.checkCancellation()
      let observation = await session.observation()
      let current = await session.captionInformation()
      let resources = await session.captionResourceUsage()
      let now = ProcessInfo.processInfo.systemUptime
      let visible = window.occlusionState.contains(.visible)
      report.elapsedSeconds = now - started
      report.lastObservation = observation
      let same = lastGeneration == observation.generation
      report.audioSamples += max(0, observation.audioSamples - (same ? lastAudio : 0))
      report.videoFrames += max(0, observation.videoFrames - (same ? lastVideo : 0))
      lastGeneration = observation.generation
      lastAudio = observation.audioSamples
      lastVideo = observation.videoFrames
      report.limits = max(report.limits, observation.limitsReached)
      if visible { report.visibleSamples += 1 } else { report.occludedSamples += 1 }
      if observation.videoWasDisplayed { report.displayedSamples += 1 }
      let clock =
        observation.position.valid
        ? Double(observation.position.value) / Double(observation.position.timescale) : .nan
      let advance = clock - previousTime
      if same, observation.state == .playing, visible, observation.videoWasDisplayed,
        observation.audioCoversClock, advance > 0, advance < 0.25, now - previousPoll < 0.25
      {
        report.activeSeconds += min(advance, now - previousPoll)
        lastProgress = now
      }
      previousTime = clock
      previousPoll = now
      for (key, value) in [
        "documents": resources.peakDocumentBytes, "snapshots": resources.peakSnapshots,
        "imageBytes": resources.peakImageBytes, "images": resources.peakImages,
        "gpuBytes": resources.peakGPUBytes,
        "runningJobs": resources.runningJobs, "pendingJobs": resources.pendingJobs,
      ] {
        report.peaks[key] = max(report.peaks[key] ?? 0, value)
      }
      guard resources.peakDocumentBytes <= 16 * 1024 * 1024, resources.peakSnapshots <= 32,
        resources.peakImageBytes <= 512 * 1024 * 1024, resources.peakImages <= 32,
        resources.peakGPUBytes <= 128 * 1024 * 1024, resources.runningJobs <= 2,
        resources.pendingJobs <= 4,
        observation.limitsReached == 0
      else { throw captionProbeError("resource limit in normal mode") }
      let presentation = await session.presentationInformation()
      if let identity = current.identity, let actual = presentation.identity,
        !presentation.frozen,
        identity.scope.sourceID != actual.scope.sourceID
          || identity.scope.generation != actual.scope.generation
      {
        report.staleAppliedSamples += 1
      }
      if current.caption.state == .failed || current.superimpose.state == .failed {
        report.failedPlaneSamples += 1
        throw captionProbeError(
          "unexpected plane failure: caption \(String(describing: current.caption.failure)), superimpose \(String(describing: current.superimpose.failure))"
        )
      }
      if current.caption.state == .available { report.captionAvailable += 1 }
      if current.superimpose.state == .available { report.superimposeAvailable += 1 }
      if current.caption.state == .hidden { report.hiddenSamples += 1 }
      if current.caption.languageTag == 0 { report.tagZeroSamples += 1 }
      if current.caption.languageTag == 1 { report.tagOneSamples += 1 }
      if current.caption.state == .available && !current.caption.textComplete {
        report.incompleteTextSamples += 1
      }
      if current.caption.state == .absent { report.absentSamples += 1 }
      if current.image?.size == CGSize(width: 3840, height: 2160), current.identity != nil,
        observation.videoWasDisplayed, visible
      {
        report.normal4KSamples += 1
      }
      if current.image?.size == CGSize(width: 1920, height: 1080), current.identity != nil,
        observation.videoWasDisplayed, visible
      {
        report.normalFillSamples += 1
      }
      if current.caption.fontRevision > 0 { report.fontRevisionSamples += 1 }
      #if KIRINO_INTERNAL_CAPTION_PROBE
        if retained == nil, current.caption.state == .available,
          current.superimpose.state == .available,
          resources.runningJobs == 0
        {
          retained = current
          retainedFonts = fonts
          let hd = try await session.renderCaptionImage(
            current.caption, target: CaptionTarget(pixelWidth: 1440, pixelHeight: 1080),
            fonts: fonts)
          guard let hd, hd.size == CGSize(width: 1440, height: 1080) else {
            throw captionProbeError("HD raster missing")
          }
          retainedHD = hd
          retainedHash = captionPixels(hd)
          report.imageJobs += 1
          let superHD = try await session.renderCaptionImage(
            current.superimpose,
            target: CaptionTarget(pixelWidth: 1440, pixelHeight: 1080), fonts: fonts)
          guard superHD?.size == CGSize(width: 1440, height: 1080) else {
            throw captionProbeError("superimpose HD raster missing")
          }
          report.imageJobs += 1
          report.imageEvidence = [
            "captionSerial": String(current.caption.documentSerial),
            "superimposeSerial": String(current.superimpose.documentSerial),
            "captionPixels": retainedHash!,
          ]
        }
      #else
        throw captionProbeError(
          "unperformed: build the internal caption harness with -DKIRINO_INTERNAL_CAPTION_PROBE -enable-testing"
        )
      #endif
      let active = report.activeSeconds
      if active > 2, !report.actions.contains("hide") {
        try await session.setCaptionSettings(CaptionSettings(visible: false), for: .caption)
        report.actions.append("hide")
      } else if active > 3, !report.actions.contains("language") {
        try await session.setCaptionSettings(
          CaptionSettings(language: .tag(1)), for: .caption)
        report.actions.append("language")
      } else if active > 4, !report.actions.contains("font") {
        fonts = CaptionFontSettings(families: [
          "Kirino-Deliberately-Missing-Family", "Hiragino Maru Gothic ProN",
        ])
        try await session.setCaptionSettings(
          CaptionSettings(language: .tag(1), fonts: fonts), for: .caption)
        report.actions.append("font")
      } else if active > 5, !report.actions.contains("fill") {
        let fill = try CaptionGeometry.forDisplay(
          pointSize: CGSize(width: 960, height: 540), backingScale: 2,
          videoSize: CGSize(width: 720, height: 480), sarNumerator: 8, sarDenominator: 9,
          mode: .fill)
        try await session.setCaptionResolution(.fixed(fill))
        await session.setVideoFit(.fill)
        report.actions.append("fill")
      } else if active > 6, !report.actions.contains("4k") {
        try await session.setCaptionResolution(.fixed(fit))
        await session.setVideoFit(.fit)
        report.actions.append("4k")
      } else if active > 7, !report.actions.contains("restore") {
        fonts = CaptionFontSettings()
        try await session.setCaptionSettings(CaptionSettings(), for: .caption)
        report.actions.append("restore")
      } else if active > 8, options.liveURL == nil, !report.actions.contains("seek") {
        _ = try await session.seek(
          toElapsed: PlaybackTime(value: 5000, timescale: 1000), mode: .exact)
        report.actions.append("seek")
      }
      if observation.state == .failed { throw captionProbeError("playback failed") }
      if observation.state == .ended {
        guard options.liveURL == nil else { throw captionProbeError("live input ended") }
        report.replays += 1
        _ = try await session.prepare(PlaybackSourceContext(source))
        try await session.play()
        previousTime = .nan
        previousPoll = ProcessInfo.processInfo.systemUptime
      }
      if visible && now - lastProgress > 15 {
        throw captionProbeError("display/clock/audio did not advance")
      }
      if report.elapsedSeconds > options.duration * 1.5 + 60 {
        throw captionProbeError("unperformed: actual display evidence did not advance")
      }
      if now - lastSave > 5 {
        report.notifications = await notices.count
        try save()
        lastSave = now
      }
      try await Task.sleep(for: .milliseconds(20))
    }
    await session.pause()
    let settleDeadline = ContinuousClock.now + .seconds(2)
    while await session.captionResourceUsage().runningJobs > 0
      && ContinuousClock.now < settleDeadline
    { try await Task.sleep(for: .milliseconds(10)) }
    try await Task.sleep(for: .milliseconds(20))
    #if KIRINO_INTERNAL_CAPTION_PROBE
      guard let retained, let retainedHash else {
        throw captionProbeError("no retained document")
      }
      let before = await session.captionInformation()
      let again = try await session.renderCaptionImage(
        retained.caption, target: CaptionTarget(pixelWidth: 1440, pixelHeight: 1080),
        fonts: retainedFonts)
      guard let again, captionPixels(again) == retainedHash, retainedHD?.size == again.size
      else { throw captionProbeError("retained pixels changed after reset/read-ahead") }
      report.retainedAfterReset = true
      report.imageJobs += 1
      let after = await session.captionInformation()
      report.imageJobsLeaveCurrentUnchanged =
        before.sequence == after.sequence && before.identity == after.identity
    #endif
    report.notifications = await notices.count
    report.sourceUnchanged = try sourceHash(options.fixture) == report.sourceSHA256
    report.runtimeEnd = try runtimeImages()
    report.runtimeUnchanged = report.runtimeStart == report.runtimeEnd
    guard report.displayedSamples > 0, report.normal4KSamples > 0, report.normalFillSamples > 0,
      report.captionAvailable > 0, report.superimposeAvailable > 0, report.hiddenSamples > 0,
      report.tagZeroSamples > 0, report.tagOneSamples > 0, report.incompleteTextSamples > 0,
      report.absentSamples > 0,
      report.fontRevisionSamples > 0, report.staleAppliedSamples == 0,
      report.audioSamples > 0,
      report.retainedAfterReset, report.imageJobsLeaveCurrentUnchanged,
      report.sourceUnchanged, report.runtimeUnchanged
    else { throw captionProbeError("caption acceptance evidence incomplete") }
    report.status = "passed"
  } catch {
    report.status = "failed"
    report.failure = String(describing: error)
  }
  await session.stop()
  do { try save() } catch { return false }
  return report.status == "passed"
}
