// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import XCTest

@testable import KirinoPlayer

private final class ImageRenderGate: @unchecked Sendable {
  let entered = DispatchSemaphore(value: 0)
  let release = DispatchSemaphore(value: 0)
  func waitForEntry() -> DispatchTimeoutResult { entered.wait(timeout: .now() + 2) }
  func render(
    _ source: DisplayImageSource, _ request: ImageCaptureRequest,
    _ captions: ImageCapture.CaptionRaster?
  ) throws -> CapturedImage {
    let result = try ImageCapture.render(source, request: request, captionRaster: captions)
    entered.signal()
    _ = release.wait(timeout: .now() + 3)
    return result
  }
}

final class ImageCaptureConcurrencyTests: XCTestCase, @unchecked Sendable {
  @OutputActor private func setup(_ gate: ImageRenderGate) async throws -> (
    PlaybackSession, FakeOutput, PlaybackCatalog
  ) {
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      imageRenderer: { try gate.render($0, $1, $2) },
      workerFactory: { FakeMediaWorker(sourceScopedIdentities: true) })
    let catalog = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let sample = try ImageSamples.video()
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: sample, kind: .video,
          trackID: catalog.tracks.first { $0.kind == .video }!.id, nativeEpoch: 0,
          formatID: 1, bytes: 8192, workerGeneration: generation,
          sampleID: VideoSampleIdentity(serial: 1, decodedFrameSerial: 1, outputIndex: 0)),
        generation: generation))
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(), kind: .audio,
          trackID: catalog.tracks.first { $0.kind == .audio }!.id, nativeEpoch: 0,
          formatID: 1, bytes: 19200), generation: generation))
    try await session.play()
    backend.displayedSample = sample
    return (session, backend, catalog)
  }
  private func wait(_ gate: ImageRenderGate) async {
    let status = await Task.detached { gate.waitForEntry() }.value
    XCTAssertEqual(status, .success)
  }
  @OutputActor func testRunningCaptureUsesCurrentAcceptedFrameWhenRendererReturnsNil() async throws
  {
    let gate = ImageRenderGate()
    gate.release.signal()
    let (session, backend, _) = try await setup(gate)
    addTeardownBlock { await session.stop() }
    backend.displayedSample = nil
    backend.currentTime = CMTime(value: 1, timescale: 60)
    let result = try await session.captureImage(.init(includeCaptions: false))
    XCTAssertEqual(result.metadata.identity.sampleID?.serial, 1)
    XCTAssertEqual(result.metadata.output, .normal)
    XCTAssertEqual(
      result.metadata.frameEvidence,
      .playbackClock(
        PlaybackTime(value: 1, timescale: 60, epoch: result.metadata.identity.scope.epoch)))
    XCTAssertEqual(result.metadata.captionStatus, .notRequested)
    XCTAssertEqual(result.image.width, 64)
  }
  @OutputActor func testDisplayedOnlyRejectsClockFrameAndDefaultRejectsExpiredFrame() async throws {
    let gate = ImageRenderGate()
    let (session, backend, _) = try await setup(gate)
    addTeardownBlock { await session.stop() }
    backend.displayedSample = nil
    backend.currentTime = CMTime(value: 1, timescale: 60)
    do {
      _ = try await session.captureImage(.init(includeCaptions: false, framePolicy: .displayedOnly))
      XCTFail("Strict capture selected a frame without renderer evidence")
    } catch {
      XCTAssertEqual(error as? ImageCaptureFailure, .unavailable(.runningObservationUnavailable))
    }
    backend.currentTime = CMTime(value: 1, timescale: 30)
    do {
      _ = try await session.captureImage(.init(includeCaptions: false))
      XCTFail("Capture selected a frame at its exclusive end")
    } catch {
      XCTAssertEqual(error as? ImageCaptureFailure, .unavailable(.runningObservationUnavailable))
    }
  }
  func testCaptureReportsAbsentForCatalogWithoutCaptionComponents() async throws {
    let gate = ImageRenderGate()
    gate.release.signal()
    let (session, _, _) = try await setup(gate)
    addTeardownBlock { await session.stop() }
    let result = try await session.captureImage(.init(framePolicy: .displayedOnly))
    XCTAssertEqual(result.metadata.captionStatus, .absent)
    XCTAssertNil(result.captions?.image)
  }
  func testCurrentPlaybackCaptureReturnsPromptlyWhenCaptionsAreUnavailable() async throws {
    let gate = ImageRenderGate()
    gate.release.signal()
    let (session, _, catalog) = try await setup(gate)
    addTeardownBlock { await session.stop() }
    let missing = PlaybackTrackID(sourceID: catalog.sourceID, value: .max)
    try await session.setCaptionSettings(.init(component: .specified(missing)), for: .caption)

    let start = ContinuousClock.now
    let acquired = try await session.captureImage()
    XCTAssertLessThan(start.duration(to: .now), .seconds(1))
    XCTAssertEqual(acquired.metadata.identity.sampleID?.serial, 1)
    guard case .unavailable = acquired.metadata.captionStatus else {
      XCTFail("Capture must report that captions could not be matched")
      return
    }
    XCTAssertNil(acquired.captions)
  }
  func testCancelDuringNoncancelableWorkDropsDeliveryAndReleasesBudget() async throws {
    let gate = ImageRenderGate()
    let (session, _, _) = try await setup(gate)
    let task = Task {
      try await session.captureImage(.init(includeCaptions: false, sdrVideo: .png))
    }
    await wait(gate)
    task.cancel()
    gate.release.signal()
    do {
      _ = try await task.value
      XCTFail("Cancelled job delivered")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .cancelled) }
    inputAssertEqual(await session.presentationResourceUsage().imageJobs, 0)
    inputAssertEqual(await session.presentationResourceUsage().imageOwners, 0)
    await session.stop()
  }
  func testStopDropsLateResultWhileAudioAndControlsContinue() async throws {
    let gate = ImageRenderGate()
    let (session, backend, catalog) = try await setup(gate)
    let task = Task {
      try await session.captureImage(.init(includeCaptions: false, sdrVideo: .png))
    }
    await wait(gate)
    let before = await OutputActor.run { backend.audioPTS.count }
    _ = await session.receive(
      .media(
        OwnedMedia(
          sample: try SyntheticSamples.audio(at: CMTime(value: 1, timescale: 10)),
          kind: .audio,
          trackID: catalog.tracks.first { $0.kind == .audio }!.id, nativeEpoch: 0,
          formatID: 1, bytes: 19200), generation: await session.generation))
    let after = await OutputActor.run { backend.audioPTS.count }
    XCTAssertGreaterThan(after, before)
    await session.pause()
    inputAssertEqual(await session.state, .paused)
    await session.stop()
    inputAssertEqual(await session.state, .idle)
    gate.release.signal()
    do {
      _ = try await task.value
      XCTFail("Old job delivered after stop")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .stale) }
    inputAssertEqual(await session.presentationResourceUsage().imageOwners, 0)
  }
  func testPublicAdmissionRejectsThirdJobWithoutQueue() async throws {
    let gate = ImageRenderGate()
    let (session, _, _) = try await setup(gate)
    let a = Task { try await session.captureImage(.init(includeCaptions: false)) }
    let b = Task { try await session.captureImage(.init(includeCaptions: false)) }
    await wait(gate)
    await wait(gate)
    do {
      _ = try await session.captureImage()
      XCTFail("Third job queued")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .busy) }
    a.cancel()
    b.cancel()
    gate.release.signal()
    gate.release.signal()
    _ = try? await a.value
    _ = try? await b.value
    inputAssertEqual(await session.presentationResourceUsage().imageJobs, 0)
    await session.stop()
  }
  func testSourceReplacementRejectsLateCapture() async throws {
    let gate = ImageRenderGate()
    let (session, _, _) = try await setup(gate)
    let capture = Task { try await session.captureImage(.init(includeCaptions: false)) }
    await wait(gate)
    _ = try await session.prepare(
      PlaybackSourceContext(.file(URL(fileURLWithPath: "/replacement"))))
    gate.release.signal()
    do {
      _ = try await capture.value
      XCTFail("Old-source image delivered")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .stale) }
    await session.stop()
  }
  func testSeekRejectsLateCapture() async throws {
    let gate = ImageRenderGate()
    let (session, _, _) = try await setup(gate)
    let generation = await session.generation
    let capture = Task { try await session.captureImage(.init(includeCaptions: false)) }
    await wait(gate)
    let seek = Task {
      try await session.seek(toElapsed: PlaybackTime(value: 0, timescale: 1), mode: .exact)
    }
    let deadline = ContinuousClock.now + .seconds(1)
    while await session.generation == generation && ContinuousClock.now < deadline {
      await Task.yield()
    }
    inputAssertTrue(await session.generation > generation)
    gate.release.signal()
    do {
      _ = try await capture.value
      XCTFail("Pre-seek image delivered")
    } catch { XCTAssertEqual(error as? ImageCaptureFailure, .stale) }
    await session.stop()
    _ = try? await seek.value
  }
}
