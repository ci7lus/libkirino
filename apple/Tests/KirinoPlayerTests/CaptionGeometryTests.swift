// SPDX-License-Identifier: MPL-2.0
import CoreGraphics
import CoreMedia
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class CaptionGeometryTests: XCTestCase, @unchecked Sendable {
  func testHDVideoAllows4KCaptionCanvas() throws {
    let target = try CaptionGeometry.forDisplay(
      pointSize: CGSize(width: 1920, height: 1080), backingScale: 2,
      videoSize: CGSize(width: 1440, height: 1080), sarNumerator: 4, sarDenominator: 3)
    XCTAssertEqual(target.pixelWidth, 3840)
    XCTAssertEqual(target.pixelHeight, 2160)
    XCTAssertEqual(target.videoRect, CGRect(x: 0, y: 0, width: 3840, height: 2160))
  }
  func testSARLetterboxCropAndBackingScale() throws {
    for scale in [CGFloat(1), 2, 3] {
      let fit = try CaptionGeometry.forDisplay(
        pointSize: CGSize(width: 320, height: 180), backingScale: scale,
        videoSize: CGSize(width: 720, height: 480), sarNumerator: 8, sarDenominator: 9)
      XCTAssertEqual(
        fit.videoRect, CGRect(x: 40 * scale, y: 0, width: 240 * scale, height: 180 * scale))
      let fill = try CaptionGeometry.forDisplay(
        pointSize: CGSize(width: 320, height: 180), backingScale: scale,
        videoSize: CGSize(width: 720, height: 480), sarNumerator: 8, sarDenominator: 9,
        mode: .fill)
      XCTAssertEqual(fill.videoRect.width, 320 * scale)
      XCTAssertEqual(fill.videoRect.height, 240 * scale)
      XCTAssertEqual(fill.videoRect.minY, -30 * scale)
    }
    for scale in [CGFloat.nan, .infinity, 0] {
      XCTAssertThrowsError(
        try CaptionGeometry.forDisplay(
          pointSize: CGSize(width: 320, height: 180), backingScale: scale,
          videoSize: CGSize(width: 720, height: 480)))
    }
    XCTAssertFalse(
      CaptionTarget(
        pixelWidth: 960, pixelHeight: 540,
        videoRect: CGRect(x: CGFloat.nan, y: 0, width: 960, height: 540)
      ).isValid)

  }
}

extension CaptionGeometryTests {
  func testResizeCoalescesAndRejectsOldCompletion() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline("p5-two-planes")
    let gate = CaptionRasterGate()
    let recorder = CaptionResultRecorder()
    let coordinator = CaptionCoordinator(
      initialGeometry: .ready(CaptionTarget(pixelWidth: 960, pixelHeight: 540)),
      raster: { doc, request, fonts in
        await gate.enter()
        return try await doc.render(request: request, fonts: fonts)
      }, apply: { await recorder.append($0) })
    let scope = CaptionScope(generation: 1, revision: 1)
    let time = PlaybackTime(value: 3000, timescale: 1000)
    await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    var deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 2 && ContinuousClock.now < deadline { await Task.yield() }
    for width in [1920, 2560, 3840] {
      try await coordinator.setTarget(
        CaptionTarget(pixelWidth: Int32(width), pixelHeight: Int32(width * 9 / 16)),
        output: .normal)
      await coordinator.request(timeline: timeline, catalog: catalog, at: time, scope: scope)
    }
    do {
      try await coordinator.setTarget(
        CaptionTarget(pixelWidth: 0, pixelHeight: 0), output: .normal)
      XCTFail("invalid target accepted")
    } catch {}
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await gate.count < 4 && ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(await gate.count, 4)
    await gate.release()
    deadline = ContinuousClock.now + .seconds(2)
    while await recorder.results.count < 2 && ContinuousClock.now < deadline {
      await Task.yield()
    }
    let results = await recorder.results
    XCTAssertEqual(results.count, 2)
    XCTAssertTrue(results.allSatisfy { $0.image?.size == CGSize(width: 3840, height: 2160) })
  }
  func testSameDocumentHasIndependentNormalAndPiPRasters() async throws {
    let (timeline, catalog) = try await CaptionSelectionTests.fixtureTimeline()
    let id = try XCTUnwrap(
      CaptionSettings().selectedComponent(in: catalog.tracks, plane: .caption))
    let doc = try XCTUnwrap(
      timeline.select(
        component: id, plane: .caption, at: PlaybackTime(value: 1500, timescale: 1000),
        settings: CaptionSettings(), revision: 1))
    let normal = CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)
    let pip = CaptionTarget(pixelWidth: 1440, pixelHeight: 1080)
    let a = try await doc.render(request: normal.request, fonts: .init())
    let b = try await doc.render(request: pip.request, fonts: .init())
    XCTAssertEqual(a.size, CGSize(width: 3840, height: 2160))
    XCTAssertEqual(b.size, CGSize(width: 1440, height: 1080))
    XCTAssertFalse(a === b)
    XCTAssertEqual(
      doc.serial, kirino_caption_snapshot_view(doc.native)?.pointee.document_serial)
  }
}

private final class GeometryWorkerFactory: @unchecked Sendable {
  private let lock = NSLock()
  private var starts = 0
  let worker = MediaWorker()
  var count: Int { lock.withLock { starts } }
  func make() -> any MediaWorking {
    lock.withLock { starts += 1 }
    return worker
  }
}
extension CaptionGeometryTests {
  @OutputActor func testResizeKeepsWorkerAndPlaybackClock() async throws {
    let factory = GeometryWorkerFactory()
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { factory.make() })
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    _ = try await session.prepare(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/p5-captions.ts"))))
    try await session.play()
    let deadline = ContinuousClock.now + .seconds(2)
    while !factory.worker.hasReachedEnd && ContinuousClock.now < deadline { await Task.yield() }
    await session.pause()
    backend.currentTime = CMTime(value: 1500, timescale: 1000)
    let starts = factory.count
    try await session.setCaptionResolution(
      .fixed(
        CaptionTarget(pixelWidth: 3840, pixelHeight: 2160)))
    let renderDeadline = ContinuousClock.now + .seconds(2)
    var info = await session.captionInformation()
    while info.caption.image?.size != CGSize(width: 3840, height: 2160)
      && ContinuousClock.now < renderDeadline
    {
      await Task.yield()
      info = await session.captionInformation()
    }
    XCTAssertEqual(info.caption.image?.size, CGSize(width: 3840, height: 2160))
    XCTAssertEqual(factory.count, starts)
    XCTAssertEqual(backend.currentTime, CMTime(value: 1500, timescale: 1000))
    do {
      try await session.setCaptionResolution(
        .fixed(CaptionTarget(pixelWidth: 0, pixelHeight: 540)))
      XCTFail("invalid target accepted")
    } catch {}
    let unchanged = await session.captionInformation()
    XCTAssertTrue(unchanged.caption.image === info.caption.image)
    await session.stop()
  }
}
