// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import CoreVideo
import XCTest

@testable import KirinoPlayer

final class VideoDecodeReportingTests: XCTestCase {
  private func sample(width: Int, height: Int) throws -> CMSampleBuffer {
    var pixel: CVPixelBuffer?
    XCTAssertEqual(
      CVPixelBufferCreate(nil, width, height, kCVPixelFormatType_32BGRA, nil, &pixel),
      kCVReturnSuccess)
    let image = try XCTUnwrap(pixel)
    var format: CMVideoFormatDescription?
    XCTAssertEqual(
      CMVideoFormatDescriptionCreateForImageBuffer(
        allocator: nil, imageBuffer: image, formatDescriptionOut: &format), noErr)
    var timing = CMSampleTimingInfo(
      duration: CMTime(value: 1, timescale: 60), presentationTimeStamp: .zero,
      decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    XCTAssertEqual(
      CMSampleBufferCreateReadyWithImageBuffer(
        allocator: nil, imageBuffer: image,
        formatDescription: try XCTUnwrap(format), sampleTiming: &timing, sampleBufferOut: &sample),
      noErr)
    return try XCTUnwrap(sample)
  }
  @OutputActor private func prepared() async throws -> PlaybackSession {
    let backend = FakeOutput()
    backend.autoComplete = true
    let session = PlaybackSession(
      output: AppleOutput(backend: backend),
      workerFactory: { FakeMediaWorker(kinds: [.video]) })
    _ = try await session.prepare(
      PlaybackSourceContext(
        .http(HTTPRequest(url: URL(string: "http://fixture.invalid/live")!, kind: .live))))
    return session
  }
  @OutputActor private func deliver(
    _ session: PlaybackSession, width: Int, height: Int, software: Bool
  ) async throws {
    let media = OwnedMedia(
      sample: try sample(width: width, height: height), kind: .video, trackID: .fixture(100),
      nativeEpoch: 0, formatID: 1, bytes: 16, videoSoftwareDecoded: software)
    _ = await session.receive(.media(media, generation: await session.generation))
  }
  private func ultraHDDiagnostics(_ events: [PlaybackEvent]) -> [PlaybackDiagnosticCause] {
    events.compactMap {
      guard case .diagnostic(let diagnostic) = $0, case .ultraHDSoftwareDecode = diagnostic.cause
      else { return nil }
      return diagnostic.cause
    }
  }
  @OutputActor func testSoftwareDecodedUltraHDIsReportedOncePerSource() async throws {
    let session = try await prepared()
    let stream = await session.events()
    let consumer = Task { () -> [PlaybackDiagnosticCause] in
      var seen: [PlaybackDiagnosticCause] = []
      for await event in stream {
        seen += ultraHDDiagnostics([event])
        if seen.count == 2 { break }
      }
      return seen
    }
    try await deliver(session, width: 1920, height: 1080, software: true)
    try await deliver(session, width: 7680, height: 4320, software: false)
    try await deliver(session, width: 7680, height: 4320, software: true)
    try await deliver(session, width: 7680, height: 4320, software: true)
    try await Task.sleep(for: .milliseconds(200))
    await session.stop()
    consumer.cancel()
    let reported = await consumer.value
    XCTAssertEqual(reported, [.ultraHDSoftwareDecode(width: 7680, height: 4320)])
  }
  @OutputActor func testDecodedVideoSettlesTheTransportCapability() async throws {
    let session = try await prepared()
    let before = await session.transportCapabilities()
    XCTAssertNotEqual(before.decode.state, .available)
    try await deliver(session, width: 1920, height: 1080, software: false)
    let after = await session.transportCapabilities()
    XCTAssertEqual(after.decode.state, .available)
    XCTAssertEqual(after.display.state, .available)
    await session.stop()
  }
  func testOnlyAFormatRefusalMarksTheTransportUnsupported() {
    func diagnostic(_ reason: PlaybackDecoderReason) -> PlaybackDiagnostic {
      PlaybackDiagnostic(
        code: 1, recoverable: false, cause: .budget(.init(budget: .decoder(reason))))
    }
    XCTAssertTrue(diagnostic(.profileUnsupported).refusedVideoFormat)
    XCTAssertTrue(diagnostic(.pixelFormatUnsupported).refusedVideoFormat)
    XCTAssertFalse(diagnostic(.resourceLimit).refusedVideoFormat)
  }
}
