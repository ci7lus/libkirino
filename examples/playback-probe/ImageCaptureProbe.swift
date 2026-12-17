// SPDX-License-Identifier: MPL-2.0
import AppKit
import CryptoKit
import Foundation
import ImageIO
import KirinoPlayer

private struct CapturedImageEvidence: Encodable {
  let source: PlaybackSourceID
  let generation, epoch: UInt64
  let sampleID: VideoSampleIdentity?
  let pts: PlaybackTime
  let videoObservation: VideoObservationStamp
  let captionObservation: VideoObservationStamp?
  let captionSequence: UInt64?
  let captureDurationMilliseconds: Double
  let output, frameEvidence, captionStatus, outputColor: String
  let playbackClock: PlaybackTime?
  let inferredColorFields, conflictingColorFields: [String]
  let encoding: String?
  let encodedSHA256: String?
}

private struct ImageCaptureProbeReport: Encodable {
  let scenario = "image-capture"
  var status = "running"
  var failure: String?
  var captures = 0
  var resultLimitRejected = false
  var releasedOwners = -1
  var retainedAfterStop = false
  var audioBefore = 0, audioAfter = 0
  var audioExpected = false
  var peakImageBytes = 0
  var dimensions: [[Int]] = []
  var images: [CapturedImageEvidence] = []
  var peakPiPBytes = 0, peakPiPGPUBytes = 0
  var stoppedCaptureUnavailable = false
}

@MainActor func runImageCaptureProbe(options: Options, show: (PlaybackSession) -> NSWindow) async
  -> Bool
{
  var report = ImageCaptureProbeReport()
  let session = await PlaybackSession()
  var held: [CapturedImage] = []
  do {
    let service = options.serviceID.map { PlaybackServiceSelector.ts(serviceID: $0) } ?? .automatic
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(options.fixture)), service: service)
    report.audioExpected = catalog.tracks.contains { $0.kind == .audio }
    await session.setMuted(true)
    let window = show(session)
    defer { window.orderOut(nil) }
    try await session.play()
    report.audioBefore = await session.observation().audioSamples
    for index in 0..<4 {
      let encoding: ImageEncoding? = index == 0 ? .png : index == 1 ? .jpeg(quality: 1) : nil
      let hdrEncoding: HDRImageEncoding? = encoding == nil ? nil : .heif(quality: 1)
      let started = DispatchTime.now().uptimeNanoseconds
      let captured = try await session.captureImage(
        .init(
          minimumOutputHeight: options.minimumOutputHeight, sdrVideo: encoding,
          hdrVideo: .preserve(hdrEncoding)))
      let captureDuration = Double(DispatchTime.now().uptimeNanoseconds - started) / 1_000_000
      guard captured.metadata.identity.sampleID != nil,
        captured.image.height >= (options.minimumOutputHeight ?? 1)
      else {
        throw NSError(domain: "ImageCaptureProbe", code: 1)
      }
      if let data = captured.encodedData {
        guard let source = CGImageSourceCreateWithData(data as CFData, nil),
          CGImageSourceCreateImageAtIndex(source, 0, nil) != nil
        else {
          throw NSError(domain: "ImageCaptureProbe", code: 2)
        }
      }
      let metadata = captured.metadata
      let (evidence, clock): (String, PlaybackTime?) =
        switch metadata.frameEvidence {
        case .renderer: ("renderer", nil)
        case .frozen: ("frozen", nil)
        case .playbackClock(let position): ("playbackClock", position)
        }
      report.images.append(
        CapturedImageEvidence(
          source: metadata.identity.scope.sourceID,
          generation: metadata.identity.scope.generation,
          epoch: metadata.identity.scope.epoch,
          sampleID: metadata.identity.sampleID, pts: metadata.identity.pts,
          videoObservation: metadata.videoObservation,
          captionObservation: metadata.captionObservation,
          captionSequence: captured.captions?.sequence,
          captureDurationMilliseconds: captureDuration,
          output: String(describing: metadata.output), frameEvidence: evidence,
          captionStatus: String(describing: metadata.captionStatus),
          outputColor: String(describing: metadata.outputColor), playbackClock: clock,
          inferredColorFields: metadata.colorInterpretation.inferredFields.map(\.rawValue).sorted(),
          conflictingColorFields: metadata.colorInterpretation.conflictingFields.map(\.rawValue)
            .sorted(),
          encoding: captured.encoding.map { String(describing: $0) },
          encodedSHA256: captured.encodedData.map {
            SHA256.hash(data: $0).map { String(format: "%02x", $0) }.joined()
          }))
      held.append(captured)
      report.captures += 1
      report.dimensions.append([captured.image.width, captured.image.height])
      try await Task.sleep(for: .milliseconds(40))
    }
    do {
      _ = try await session.captureImage()
    } catch ImageCaptureFailure.busy { report.resultLimitRejected = true }
    report.audioAfter = await session.observation().audioSamples
    let audioDeadline = ContinuousClock.now + .seconds(2)
    while report.audioExpected && report.audioAfter <= report.audioBefore
      && ContinuousClock.now < audioDeadline
    {
      try await Task.sleep(for: .milliseconds(20))
      report.audioAfter = await session.observation().audioSamples
    }
    report.peakImageBytes = await session.presentationResourceUsage().peakImageBytes
    let usage = await session.presentationResourceUsage()
    report.peakPiPBytes = usage.peakPiPBytes
    report.peakPiPGPUBytes = usage.peakPiPGPUBytes
    await session.stop()
    do { _ = try await session.captureImage() } catch ImageCaptureFailure.unavailable {
      report.stoppedCaptureUnavailable = true
    }
    report.retainedAfterStop = held.allSatisfy {
      $0.image.width > 0 && $0.image.dataProvider != nil
    }
    held.removeAll()
    try await Task.sleep(for: .milliseconds(100))
    report.releasedOwners = await session.presentationResourceUsage().imageOwners
    guard report.captures == 4, report.resultLimitRejected, report.retainedAfterStop,
      report.releasedOwners == 0, !report.audioExpected || report.audioAfter > report.audioBefore,
      report.stoppedCaptureUnavailable
    else {
      throw NSError(domain: "ImageCaptureProbe", code: 3)
    }
    report.status = "completed"
  } catch {
    report.failure = String(describing: error)
    report.status = "failed"
    await session.stop()
  }
  do {
    try FileManager.default.createDirectory(
      at: options.report.deletingLastPathComponent(),
      withIntermediateDirectories: true)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    try encoder.encode(report).write(to: options.report, options: .atomic)
  } catch { return false }
  return report.status == "completed"
}
