// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class PlaybackDiagnosticTests: XCTestCase, @unchecked Sendable {
  func testUnrecognizedInputRemainsUnsupportedWithExplicitService() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data(repeating: 0x41, count: 1024).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    for selector in [PlaybackServiceSelector.automatic, .ts(serviceID: 1)] {
      do {
        _ = try await session.prepare(PlaybackSourceContext(.file(url)), service: selector)
        XCTFail("unrecognized input was admitted")
      } catch {
        XCTAssertEqual(error as? PlaybackFailure, .unsupported)
      }
      await session.stop()
    }
  }

  func testDVROpenFailurePublishesResourceContext() async throws {
    let input = try LiveInputSession(
      request: .init(url: URL(string: "http://127.0.0.1/unused")!, kind: .live),
      configuration: .init(maxTotalBytes: 8 << 20))
    var limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    limits.jobs = 0
    let configuration = DVRConfiguration(
      buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 188 * 64),
      resourceLimits: limits)
    let owner = try DVRSession(configuration: configuration)
    let scope = try NativeDVRScope(configuration: configuration, input: input)
    let data = dvrTransport()
    try data.withUnsafeBytes {
      try checkDVRResult(
        kirino_dvr_feed(
          scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, 0, nil),
        operation: .feed, stage: .feed)
    }
    let snapshot = try scope.snapshot(lifecycle: .receiving)
    var position = try XCTUnwrap(snapshot.ranges.first?.begin).native
    var result = KirinoDVRReaderResult()
    XCTAssertEqual(kirino_dvr_reader_create(scope.handle, &position, &result, nil), KIRINO_OK)
    let reader = NativeDVRReader(handle: try XCTUnwrap(result.reader), scope: scope)
    let payload = DVRPlaybackSource(
      owner: owner, input: input, scope: scope, reader: reader,
      requested: DVRPosition(position), accessPoint: DVRPosition(result.access_point),
      clock: DVRClockBinding(result.clock), reception: .init(receptionID: 1, connectionRevision: 1))
    let used = scope.statusValue().memory.reserved_bytes
    let blocker = try scope.reserve(
      (4 << 20) - Int(used) - 512, operation: .reserve, stage: .reserve)
    let worker = MediaWorker()
    worker.start(
      source: PreparedSource(dvr: payload), purpose: .dvrPlayback, service: .ts(serviceID: 100),
      generation: 77)
    var diagnostic: PlaybackDiagnostic?
    for await event in worker.events {
      if case .failed(_, _, let value, _) = event {
        diagnostic = value
        break
      }
    }
    worker.cancel()
    await worker.join()
    withExtendedLifetime(blocker) {}
    XCTAssertEqual(diagnostic?.dvrContext?.stage, .reserve)
    XCTAssertEqual(diagnostic?.dvrContext?.resource?.kind, .total)
    XCTAssertEqual(diagnostic?.context?.generation, 77)
  }
  func testEqualNumericCodesPreserveDifferentDiagnosticOrigins() async throws {
    let native = PlaybackDiagnostic(
      nativeStatus: KIRINO_NO_MEMORY,
      origin: .workerStep, generation: 2)
    let audio = PlaybackDiagnostic.platform(
      NSError(domain: "AudioDomain", code: 8),
      origin: .outputAudio, generation: 2)
    let video = PlaybackDiagnostic.platform(
      NSError(domain: "VideoDomain", code: 8),
      origin: .outputVideo, generation: 2)
    XCTAssertEqual(native.code, audio.code)
    XCTAssertEqual(audio.code, video.code)
    XCTAssertEqual(native.context?.nativeStatus, 8)
    XCTAssertEqual(audio.context?.platformError, .nsError(domain: "AudioDomain", code: 8))
    XCTAssertNil(audio.context?.nativeStatus)
    XCTAssertEqual(video.origin, .outputVideo)
    XCTAssertNil(
      PlaybackDiagnostic.platform(
        NSError(domain: "AudioDomain", code: 7),
        origin: .outputAudio, generation: 2
      ).cause)
  }

  func testWorkerFailurePreservesNativeStatusAndGeneration() async throws {
    let worker = FakeMediaWorker()
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { worker })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let generation = await session.generation
    let diagnostic = PlaybackDiagnostic(
      nativeStatus: KIRINO_NO_MEMORY,
      origin: .workerOpen, generation: generation)
    var iterator = (await session.events()).makeAsyncIterator()
    _ = await session.receive(
      .failed(.failed(code: 8), generation: generation, diagnostic: diagnostic))
    var observed: PlaybackDiagnostic?
    while let event = await iterator.next() {
      if case .failure(let report) = event {
        observed = report.diagnostic
        break
      }
    }
    XCTAssertEqual(observed, diagnostic)
    XCTAssertEqual(observed?.context?.generation, generation)
    await session.stop()
  }

  func testStepFailureAndMetadataFailureAreBothPreserved() {
    var detail = KirinoAppleFailureDetail()
    XCTAssertEqual(
      kirino_apple_record_step_failure(KIRINO_IO_ERROR, KIRINO_LIMIT, &detail), KIRINO_IO_ERROR)
    let diagnostic = PlaybackDiagnostic(detail, generation: 42)
    XCTAssertEqual(diagnostic.code, Int32(KIRINO_IO_ERROR.rawValue))
    XCTAssertEqual(diagnostic.context?.nativeStatus, Int32(KIRINO_IO_ERROR.rawValue))
    XCTAssertEqual(diagnostic.context?.metadataStatus, Int32(KIRINO_LIMIT.rawValue))
    XCTAssertEqual(diagnostic.context?.generation, 42)
    XCTAssertEqual(diagnostic.origin, .workerStep)
  }

  func testStepRecordKeepsAnOperationSetByTheConverter() {
    var detail = KirinoAppleFailureDetail()
    detail.operation = KIRINO_APPLE_FAILURE_FRAME_CONVERSION
    XCTAssertEqual(
      kirino_apple_record_step_failure(KIRINO_IO_ERROR, KIRINO_OK, &detail), KIRINO_IO_ERROR)
    XCTAssertEqual(detail.operation, KIRINO_APPLE_FAILURE_FRAME_CONVERSION)
    XCTAssertEqual(detail.primary_status, KIRINO_IO_ERROR)
    XCTAssertEqual(PlaybackDiagnostic(detail, generation: 1).origin, .workerStep)
  }

  func testNativeOpenFailureReachesPublishedDiagnostic() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data(repeating: 0, count: 8192).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { MediaWorker() })
    let stream = await session.events()
    do {
      _ = try await session.prepare(PlaybackSourceContext(.file(url)))
      XCTFail("invalid transport was admitted")
    } catch {}
    var iterator = stream.makeAsyncIterator()
    var diagnostic: PlaybackDiagnostic?
    while let event = await iterator.next() {
      if case .failure(let report) = event {
        diagnostic = report.diagnostic
        break
      }
    }
    XCTAssertEqual(diagnostic?.origin, .workerOpen)
    inputAssertEqual(diagnostic?.context?.generation, await session.generation)
    XCTAssertEqual(diagnostic?.context?.nativeStatus, diagnostic?.code)
    XCTAssertNotNil(diagnostic?.context?.nativeStatus)
    inputAssertEqual(await session.failureReport?.diagnostic, diagnostic)
    let late = await session.events()
    print("native open published diagnostic \(String(describing: diagnostic))")
    await session.stop()
    inputAssertTrue(await session.failureReport == nil)
    var lateIterator = late.makeAsyncIterator()
    inputAssertEqual(await lateIterator.next(), .state(.failed))
    let next = await lateIterator.next()
    if case .failure(let report) = next {
      XCTAssertEqual(report.diagnostic, diagnostic)
    } else {
      XCTFail("late subscription lost terminal failure: \(String(describing: next))")
    }
  }

  func testNativeOpenWritesBorrowedFailureBeforeReturning() {
    var detail = KirinoAppleFailureDetail()
    var prepared: OpaquePointer?
    var worker: OpaquePointer?
    let status = kirino_apple_worker_open_prepared(&prepared, nil, nil, nil, &worker, nil, &detail)
    XCTAssertEqual(status, KIRINO_INVALID_DATA)
    XCTAssertEqual(detail.operation, KIRINO_APPLE_FAILURE_WORKER_OPEN)
    XCTAssertEqual(detail.primary_status, status)
    XCTAssertNil(worker)
  }

  func testRendererFailurePublishesOwnedPlatformContext() async throws {
    for origin in [PlaybackDiagnosticOrigin.outputAudio, .outputVideo] {
      let backend = await OutputActor.run {
        let value = FakeOutput()
        value.autoComplete = true
        return value
      }
      let session = PlaybackSession(
        output: await AppleOutput(backend: backend),
        workerFactory: { FakeMediaWorker() })
      _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
      let generation = await session.generation
      let stream = await session.events()
      let observed = Task<PlaybackDiagnostic?, Never> {
        for await event in stream {
          if case .failure(let report) = event { return report.diagnostic }
        }
        return nil as PlaybackDiagnostic?
      }
      await OutputActor.run {
        backend.onEvent?(
          .failed(
            code: 8, origin: origin,
            platformError: .nsError(domain: "RendererDomain", code: 8)))
      }
      let diagnostic = await observed.value
      XCTAssertEqual(diagnostic?.origin, origin)
      XCTAssertEqual(diagnostic?.context?.generation, generation)
      XCTAssertEqual(
        diagnostic?.context?.platformError, .nsError(domain: "RendererDomain", code: 8))
      XCTAssertNil(diagnostic?.context?.nativeStatus)
      await session.stop()
    }
  }

  func testRetiredWorkerFailureCannotFailCurrentGeneration() async throws {
    let output = await OutputActor.run {
      let backend = FakeOutput()
      backend.autoComplete = true
      return AppleOutput(backend: backend)
    }
    let session = PlaybackSession(output: output, workerFactory: { FakeMediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture"))))
    let old = await session.generation
    _ = try await session.prepare(PlaybackSourceContext(.file(URL(fileURLWithPath: "/fixture2"))))
    _ = await session.receive(
      .failed(
        .failed(code: 8), generation: old,
        diagnostic: PlaybackDiagnostic(
          nativeStatus: KIRINO_NO_MEMORY,
          origin: .workerStep, generation: old)))
    inputAssertEqual(await session.state, .ready)
    await session.stop()
  }
}
