import AVFoundation
// SPDX-License-Identifier: MPL-2.0
import AppKit
import CoreGraphics
import CoreMedia
import Foundation
import ScreenCaptureKit

struct Options {
  let targetPID: pid_t
  let duration: Double
  let output: URL
  let report: URL

  static let usage = """
    Usage: capture-rendered-audio --target-pid PID --duration SECONDS --output-wav PATH --report PATH
           KirinoCapture --screenshot --target-pid PID --window-id ID --output-png PATH --report PATH
           KirinoCapture --preflight | --request-permission

    Records only the io.github.ci7lus.libkirino.test process through ScreenCaptureKit.
    The microphone and screen outputs are disabled. The target must remain audible.
    Audio is captured after the application's renderer, at 48000 Hz stereo.
    Output paths must not already exist. Missing permission fails without requesting it. This helper does not change mute or volume.
    Preflight checks permission without enumeration or capture.
    """

  init(_ arguments: [String]) throws {
    var values: [String: String] = [:]
    guard arguments.count == 8 else { throw Failure.message(Self.usage) }
    for index in stride(from: 0, to: arguments.count, by: 2) {
      let key = arguments[index]
      guard ["--target-pid", "--duration", "--output-wav", "--report"].contains(key),
        values[key] == nil
      else { throw Failure.message(Self.usage) }
      values[key] = arguments[index + 1]
    }
    guard let pid = values["--target-pid"].flatMap(Int32.init), pid > 0,
      let duration = values["--duration"].flatMap(Double.init),
      duration.isFinite, duration > 0, duration <= 3600,
      let output = values["--output-wav"], let report = values["--report"]
    else {
      throw Failure.message(Self.usage)
    }
    self.targetPID = pid
    self.duration = duration
    self.output = URL(fileURLWithPath: output).standardizedFileURL
    self.report = URL(fileURLWithPath: report).standardizedFileURL
    guard self.output != self.report else {
      throw Failure.message("WAV and report paths must differ.")
    }
    guard self.output.pathExtension.lowercased() == "wav" else {
      throw Failure.message("Output must use .wav.")
    }
    for url in [self.output, self.report] {
      guard !FileManager.default.fileExists(atPath: url.path) else {
        throw Failure.message("Refusing to overwrite \(url.path).")
      }
      var directory: ObjCBool = false
      guard
        FileManager.default.fileExists(
          atPath: url.deletingLastPathComponent().path, isDirectory: &directory),
        directory.boolValue
      else { throw Failure.message("Parent directory does not exist for \(url.path).") }
    }
  }
}

enum Failure: Error, LocalizedError {
  case message(String)
  var errorDescription: String? {
    if case .message(let message) = self { return message }
    return nil
  }
}

struct BufferEvent: Encodable {
  let callback: Int
  let arrivalUptimeSeconds: Double
  let ptsValue: Int64
  let ptsTimescale: Int32
  let ptsSeconds: Double
  let frameCount: Int
  let sampleRate: Double
  let channels: UInt32
  let sampleFormat: String
  let fileStartFrame: Int64
  let ptsGapFrames: Int64
  let insertedSilenceFrames: Int64
}

struct CaptureReport: Encodable {
  var schemaVersion = 1
  var status = "not_started"
  var failure: String?
  let targetPID: pid_t
  var targetBundleIdentifier = "io.github.ci7lus.libkirino.test"
  var targetApplicationName: String?
  var displayID: UInt32?
  let requestedDurationSeconds: Double
  let outputWAV: String
  let requestedSampleRate = 48000
  let requestedChannels = 2
  let microphoneCaptureEnabled = false
  let screenOutputRegistered = false
  let targetOnlyApplicationFilter = true
  let preflightScreenRecordingGranted: Bool
  var startUTC: String?
  var endUTC: String?
  var elapsedCaptureSeconds: Double?
  var callbackCount = 0
  var invalidCallbackCount = 0
  var totalCapturedFrames: Int64 = 0
  var totalWAVFrames: Int64 = 0
  var insertedSilenceFrames: Int64 = 0
  var timestampDiscontinuityCount = 0
  var peakAbsoluteSample: Float = 0
  var nonzeroCapturedSamples: Int64 = 0
  var rmsCapturedSample: Double?
  var events: [BufferEvent] = []
  let interpretation =
    "WAV contains captured renderer output, with explicit zero padding for positive capture timestamp gaps. Any timestamp discontinuity or capture failure prevents a continuity verdict from this recording alone. Stereo 48000 Hz is the system capture format and does not preserve source PCM format or multichannel layout. No microphone or screen sample output is registered. This captures the application audio stream before the physical speaker and does not prove acoustic speaker output."
}

final class AudioCapture: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
  let queue = DispatchQueue(label: "org.libkirino.dev.rendered-audio-capture")
  private var report: CaptureReport
  private var audioFile: AVAudioFile?
  private var format: AVAudioFormat?
  private var previousEndPTS: Double?
  private var sampleSquareSum: Double = 0
  private var sampleCount: Int64 = 0

  init(options: Options) {
    self.report = CaptureReport(
      targetPID: options.targetPID,
      requestedDurationSeconds: options.duration,
      outputWAV: options.output.path,
      preflightScreenRecordingGranted: CGPreflightScreenCaptureAccess()
    )
    super.init()
  }

  func update(_ change: (inout CaptureReport) -> Void) { queue.sync { change(&report) } }

  func stream(_ stream: SCStream, didStopWithError error: Error) {
    queue.async { self.report.failure = "Stream stopped: \(Self.describe(error))" }
  }

  func stream(
    _ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer,
    of type: SCStreamOutputType
  ) {
    guard type == .audio else { return }
    report.callbackCount += 1
    guard report.failure == nil else { return }
    do { try consume(sampleBuffer) } catch { report.failure = Self.describe(error) }
  }

  private func consume(_ sampleBuffer: CMSampleBuffer) throws {
    guard CMSampleBufferIsValid(sampleBuffer), CMSampleBufferDataIsReady(sampleBuffer),
      let description = CMSampleBufferGetFormatDescription(sampleBuffer)
    else {
      report.invalidCallbackCount += 1
      throw Failure.message("Invalid or unready audio callback.")
    }
    let format = AVAudioFormat(cmAudioFormatDescription: description)
    let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
    let seconds = CMTimeGetSeconds(pts)
    let frameCount = CMSampleBufferGetNumSamples(sampleBuffer)
    guard seconds.isFinite, frameCount > 0, frameCount <= Int(UInt32.max),
      format.commonFormat == .pcmFormatFloat32,
      format.sampleRate == 48000, format.channelCount == 2
    else {
      throw Failure.message(
        "Unexpected audio format or timestamp: \(format), PTS=\(pts), frames=\(frameCount).")
    }
    if let priorFormat = self.format, priorFormat != format {
      throw Failure.message("Capture PCM format changed during recording.")
    }
    if audioFile == nil {
      self.format = format
      var settings = format.settings
      settings[AVLinearPCMBitDepthKey] = 32
      settings[AVLinearPCMIsFloatKey] = true
      settings[AVLinearPCMIsNonInterleaved] = false
      audioFile = try AVAudioFile(
        forWriting: URL(fileURLWithPath: report.outputWAV),
        settings: settings,
        commonFormat: .pcmFormatFloat32,
        interleaved: format.isInterleaved
      )
    }
    guard let audioFile else { throw Failure.message("Audio file was not initialized.") }
    var bufferListSize = 0
    var retainedBlock: CMBlockBuffer?
    let sizingStatus = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
      sampleBuffer, bufferListSizeNeededOut: &bufferListSize,
      bufferListOut: nil, bufferListSize: 0,
      blockBufferAllocator: nil, blockBufferMemoryAllocator: nil,
      flags: 0, blockBufferOut: nil
    )
    guard sizingStatus == noErr, bufferListSize > 0 else {
      throw Failure.message("Cannot size captured audio buffer list, OSStatus \(sizingStatus).")
    }
    let allocation = UnsafeMutableRawPointer.allocate(byteCount: bufferListSize, alignment: 16)
    defer { allocation.deallocate() }
    let bufferList = allocation.bindMemory(to: AudioBufferList.self, capacity: 1)
    let status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
      sampleBuffer, bufferListSizeNeededOut: nil,
      bufferListOut: bufferList, bufferListSize: bufferListSize,
      blockBufferAllocator: nil, blockBufferMemoryAllocator: nil,
      flags: UInt32(kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment),
      blockBufferOut: &retainedBlock
    )
    guard status == noErr,
      let pcm = AVAudioPCMBuffer(pcmFormat: format, bufferListNoCopy: bufferList)
    else {
      throw Failure.message("Cannot access captured PCM, OSStatus \(status).")
    }
    defer { withExtendedLifetime(retainedBlock) {} }
    pcm.frameLength = AVAudioFrameCount(frameCount)
    let gap = previousEndPTS.map { Int64(((seconds - $0) * format.sampleRate).rounded()) } ?? 0
    let padding = gap > 2 ? gap : 0
    if abs(gap) > 2 { report.timestampDiscontinuityCount += 1 }
    report.events.append(
      BufferEvent(
        callback: report.callbackCount,
        arrivalUptimeSeconds: ProcessInfo.processInfo.systemUptime,
        ptsValue: pts.value, ptsTimescale: pts.timescale, ptsSeconds: seconds,
        frameCount: frameCount, sampleRate: format.sampleRate, channels: format.channelCount,
        sampleFormat: String(describing: format),
        fileStartFrame: report.totalWAVFrames + padding,
        ptsGapFrames: gap, insertedSilenceFrames: padding
      ))
    guard gap >= -2 else {
      throw Failure.message(
        "Overlapping capture timestamps, \(gap) frames. Recording is inconclusive.")
    }
    guard padding <= 48000 * 60 else {
      throw Failure.message("Capture timestamp gap exceeds 60 seconds. Recording is inconclusive.")
    }
    if padding > 0 {
      var remaining = padding
      while remaining > 0 {
        let count = AVAudioFrameCount(min(remaining, 48000))
        guard let silence = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: count) else {
          throw Failure.message("Cannot allocate gap padding.")
        }
        silence.frameLength = count
        for buffer in UnsafeMutableAudioBufferListPointer(silence.mutableAudioBufferList) {
          if let data = buffer.mData { memset(data, 0, Int(buffer.mDataByteSize)) }
        }
        try audioFile.write(from: silence)
        remaining -= Int64(count)
      }
      report.insertedSilenceFrames += padding
      report.totalWAVFrames += padding
    }
    try withExtendedLifetime(retainedBlock) { try audioFile.write(from: pcm) }
    for buffer in UnsafeMutableAudioBufferListPointer(bufferList) {
      guard let data = buffer.mData else { continue }
      let samples = data.assumingMemoryBound(to: Float.self)
      for index in 0..<(Int(buffer.mDataByteSize) / MemoryLayout<Float>.size) {
        let sample = samples[index]
        guard sample.isFinite else {
          throw Failure.message("Captured PCM contains a nonfinite sample.")
        }
        report.peakAbsoluteSample = max(report.peakAbsoluteSample, abs(sample))
        if sample != 0 { report.nonzeroCapturedSamples += 1 }
        sampleSquareSum += Double(sample) * Double(sample)
        sampleCount += 1
      }
    }
    report.totalCapturedFrames += Int64(frameCount)
    report.totalWAVFrames += Int64(frameCount)
    previousEndPTS = seconds + Double(frameCount) / format.sampleRate
  }

  func finish(reportURL: URL) throws -> CaptureReport {
    try queue.sync {
      audioFile = nil
      if report.failure == nil && report.totalCapturedFrames == 0 {
        report.failure =
          "No audio samples were delivered. Permission, target selection, playback, or capture failed."
      }
      if sampleCount > 0 { report.rmsCapturedSample = sqrt(sampleSquareSum / Double(sampleCount)) }
      report.status = report.failure == nil ? "captured" : "failed"
      let encoder = JSONEncoder()
      encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
      try encoder.encode(report).write(to: reportURL, options: .atomic)
      return report
    }
  }

  static func describe(_ error: Error) -> String {
    let error = error as NSError
    var message = "\(error.domain) code \(error.code): \(error.localizedDescription)"
    if error.domain == SCStreamErrorDomain && error.code == -3801 {
      message +=
        " Grant Screen & System Audio Recording permission to KirinoCapture, then relaunch the same app. No microphone permission is required."
    }
    return message
  }
}

@main
struct Main {
  static func log(_ text: String) {
    try? FileHandle.standardOutput.write(contentsOf: Data((text + "\n").utf8))
  }

  @MainActor
  static func screenshot(_ arguments: [String]) async throws {
    guard arguments.count == 8 else { throw Failure.message(Options.usage) }
    var values: [String: String] = [:]
    for i in stride(from: 0, to: arguments.count, by: 2) {
      let key = arguments[i]
      guard ["--target-pid", "--window-id", "--output-png", "--report"].contains(key),
        values[key] == nil
      else { throw Failure.message(Options.usage) }
      values[key] = arguments[i + 1]
    }
    guard let pid = values["--target-pid"].flatMap(Int32.init), pid > 0,
      let windowID = values["--window-id"].flatMap(UInt32.init),
      let output = values["--output-png"], let report = values["--report"],
      output != report, output.hasSuffix(".png")
    else { throw Failure.message(Options.usage) }
    for path in [output, report] {
      guard !FileManager.default.fileExists(atPath: path) else {
        throw Failure.message("Refusing to overwrite capture output.")
      }
    }
    let content = try await SCShareableContent.excludingDesktopWindows(
      true, onScreenWindowsOnly: true)
    guard
      let window = content.windows.first(where: {
        $0.windowID == windowID && $0.owningApplication?.processID == pid
      }),
      let owner = window.owningApplication,
      owner.bundleIdentifier == "io.github.ci7lus.libkirino.test"
        || owner.bundleIdentifier.hasPrefix("io.github.ci7lus.libkirino.test.")
    else {
      throw Failure.message(
        "Requested window does not belong to the selected libkirino test process.")
    }
    let filter = SCContentFilter(desktopIndependentWindow: window)
    let configuration = SCStreamConfiguration()
    let scale = Double(filter.pointPixelScale)
    configuration.width = max(1, Int(filter.contentRect.width * scale))
    configuration.height = max(1, Int(filter.contentRect.height * scale))
    configuration.showsCursor = false
    let image = try await SCScreenshotManager.captureImage(
      contentFilter: filter, configuration: configuration)
    let bitmap = NSBitmapImageRep(cgImage: image)
    guard let png = bitmap.representation(using: .png, properties: [:]) else {
      throw Failure.message("PNG encoding failed.")
    }
    try png.write(to: URL(fileURLWithPath: output), options: .withoutOverwriting)
    let receipt: [String: Any] = [
      "status": "captured", "targetPID": pid,
      "targetBundleIdentifier": owner.bundleIdentifier, "windowID": windowID,
      "width": image.width, "height": image.height, "microphoneCaptureEnabled": false,
    ]
    try JSONSerialization.data(withJSONObject: receipt, options: [.prettyPrinted, .sortedKeys])
      .write(to: URL(fileURLWithPath: report), options: .withoutOverwriting)
    log("SCREENSHOT_FINISHED window=\(windowID)")
  }

  @MainActor static func main() async {
    _ = NSApplication.shared
    let supplied = Array(CommandLine.arguments.dropFirst())
    let arguments = supplied
    if arguments == ["--help"] || arguments == ["-h"] {
      log(Options.usage)
      return
    }
    if arguments == ["--request-permission"] {
      log("screenRecordingGranted=\(CGRequestScreenCaptureAccess())")
      return
    }
    let granted = CGPreflightScreenCaptureAccess()
    if arguments == ["--preflight"] {
      log("screenRecordingGranted=\(granted)")
      return
    }
    guard granted else {
      log(
        "PERMISSION_REQUIRED: grant Screen & System Audio Recording to KirinoCapture, then relaunch. No permission request was made."
      )
      exit(3)
    }
    if arguments.first == "--screenshot" {
      do { try await screenshot(Array(arguments.dropFirst())) } catch {
        log(error.localizedDescription)
        exit(1)
      }
      return
    }
    let options: Options
    do { options = try Options(arguments) } catch {
      log(error.localizedDescription)
      exit(2)
    }
    let capture = AudioCapture(options: options)
    var stream: SCStream?
    var startUptime: Double?
    do {
      let content = try await SCShareableContent.excludingDesktopWindows(
        true, onScreenWindowsOnly: false)
      guard let target = content.applications.first(where: { $0.processID == options.targetPID })
      else {
        throw Failure.message(
          "Target PID \(options.targetPID) is not a shareable application. No capture was started.")
      }
      guard
        target.bundleIdentifier == "io.github.ci7lus.libkirino.test"
          || target.bundleIdentifier.hasPrefix("io.github.ci7lus.libkirino.test.")
      else {
        throw Failure.message(
          "PID \(options.targetPID) belongs to \(target.bundleIdentifier). Refusing to capture another application."
        )
      }
      guard let display = content.displays.first else {
        throw Failure.message("No shareable display. No capture was started.")
      }
      capture.update {
        $0.targetBundleIdentifier = target.bundleIdentifier
        $0.targetApplicationName = target.applicationName
        $0.displayID = display.displayID
      }
      let filter = SCContentFilter(display: display, including: [target], exceptingWindows: [])
      let configuration = SCStreamConfiguration()
      configuration.capturesAudio = true
      configuration.sampleRate = 48000
      configuration.channelCount = 2
      configuration.excludesCurrentProcessAudio = true
      if #available(macOS 15.0, *) { configuration.captureMicrophone = false }
      configuration.width = 2
      configuration.height = 2
      configuration.showsCursor = false
      configuration.minimumFrameInterval = CMTime(value: 1, timescale: 1)
      let activeStream = SCStream(filter: filter, configuration: configuration, delegate: capture)
      try activeStream.addStreamOutput(capture, type: .audio, sampleHandlerQueue: capture.queue)
      stream = activeStream
      try await activeStream.startCapture()
      startUptime = ProcessInfo.processInfo.systemUptime
      capture.update { $0.startUTC = ISO8601DateFormatter().string(from: Date()) }
      log(
        "CAPTURE_READY pid=\(options.targetPID) bundle=io.github.ci7lus.libkirino.test duration=\(options.duration) output=\(options.output.path)"
      )
      try await Task.sleep(nanoseconds: UInt64(options.duration * 1_000_000_000))
      try await activeStream.stopCapture()
      stream = nil
    } catch {
      capture.update { $0.failure = AudioCapture.describe(error) }
      if let stream { try? await stream.stopCapture() }
    }
    capture.update {
      $0.endUTC = ISO8601DateFormatter().string(from: Date())
      $0.elapsedCaptureSeconds = startUptime.map { ProcessInfo.processInfo.systemUptime - $0 }
    }
    do {
      let report = try capture.finish(reportURL: options.report)
      log(
        "CAPTURE_FINISHED status=\(report.status) callbacks=\(report.callbackCount) capturedFrames=\(report.totalCapturedFrames) timestampDiscontinuities=\(report.timestampDiscontinuityCount) report=\(options.report.path)"
      )
      if let failure = report.failure {
        log(failure)
        exit(1)
      }
    } catch {
      log("Cannot write capture report: \(AudioCapture.describe(error))")
      exit(1)
    }
  }
}
