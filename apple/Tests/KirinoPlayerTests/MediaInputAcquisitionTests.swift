// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class MediaInputAcquisitionTests: XCTestCase, @unchecked Sendable {
  private func source(_ name: String) throws -> PreparedSource {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    return try PreparedSource(
      PlaybackSourceContext(.file(root.appendingPathComponent(".local/fixtures/\(name)"))))
  }
  func testObservedMMTCreatesAnMMTObserverBeforeMediaConsumption() async throws {
    let prepared: PreparedSource
    if let path = ProcessInfo.processInfo.environment["KIRINO_MMT_FIXTURE"] {
      prepared = try PreparedSource(PlaybackSourceContext(.file(URL(fileURLWithPath: path))))
    } else {
      prepared = try source("mmt-information.mmts")
    }
    let raw = try await prepared.open(purpose: .prepare)
    defer { raw.driver.cancel() }
    var config = KirinoAppleWorkerConfig()
    let opened = try OpenedMediaInput(raw: raw, prepared: prepared, config: &config)
    XCTAssertEqual(opened.transport, .mmt)
    XCTAssertEqual(opened.info.input.inner, KIRINO_INNER_MMT)
    XCTAssertEqual(opened.info.input.source.value, raw.sourceID.value)
    var snapshot: OpaquePointer?
    XCTAssertEqual(kirino_analysis_snapshot(opened.analysis.handle, 0, &snapshot), KIRINO_OK)
    let owned = try XCTUnwrap(snapshot)
    defer { kirino_si_snapshot_release(owned) }
    XCTAssertNotNil(kirino_si_snapshot_mmt_evidence(owned))
    var progress = KirinoAnalysisProgress()
    XCTAssertEqual(kirino_analysis_progress(opened.analysis.handle, &progress), KIRINO_OK)
    XCTAssertEqual(progress.input_bytes, 0)
  }
  func testAReplacedRawOpenCannotPublishMediaObservation() async throws {
    let prepared = try source("mpeg2-mono.ts")
    let old = try await prepared.open(purpose: .prepare)
    let current = try await prepared.open(purpose: .prepare)
    defer {
      old.driver.cancel()
      current.driver.cancel()
    }
    var config = KirinoAppleWorkerConfig()
    XCTAssertThrowsError(try OpenedMediaInput(raw: old, prepared: prepared, config: &config)) {
      error in
      guard let failure = error as? MediaOpenFailure else { return XCTFail("\(error)") }
      XCTAssertEqual(failure.error as? InputFailure, .cancelled)
      XCTAssertEqual(failure.phase, .analysisCreate)
    }
    let media = try OpenedMediaInput(raw: current, prepared: prepared, config: &config)
    XCTAssertEqual(media.transport, .ts)
  }
  /// A recording may begin several megabytes before its first TLV context.
  /// Buffering must not stop the probe earlier.
  func testBufferedMMTRecordingIsIdentifiedByALateContext() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let null = Data([0x7f, 0xff, 0x0f, 0xfc]) + Data(repeating: 0xff, count: 4092)
    var data = Data()
    for _ in 0..<(5 * 1024 * 1024 / null.count) { data.append(null) }
    let contextBegin = data.count
    data.append(
      try Data(contentsOf: root.appendingPathComponent(".local/fixtures/mmt-information.mmts")))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
    let prepared = try PreparedSource(
      context,
      buffering: .init(
        buffers: .init(
          pastBufferBytes: 1024 * 1024, futureBufferBytes: 65536)))
    let raw = try await prepared.open(purpose: .prepare)
    defer { raw.driver.cancel() }
    var config = KirinoAppleWorkerConfig()
    let media = try OpenedMediaInput(raw: raw, prepared: prepared, config: &config)
    XCTAssertEqual(media.transport, .mmt)
    XCTAssertGreaterThan(media.info.input.observed_bytes, UInt64(contextBegin))
    XCTAssertEqual(raw.driver.seek(0, whence: KIRINO_SEEK_SET).status, KIRINO_OK)
    guard case .bytes(let first, let offset) = raw.driver.read(4096) else {
      return XCTFail("the prefix is not readable")
    }
    XCTAssertEqual(offset, 0)
    XCTAssertEqual(first, data.prefix(first.count))
  }
  func testBufferedMMTRecordingReadsThroughWithoutCaching() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/mmt-information.mmts"))
    let server = try HTTPFixtureServer(.range, body: data)
    defer { server.stop() }
    let context = try PlaybackSourceContext(.http(.init(url: server.url, kind: .recording)))
    let prepared = try PreparedSource(
      context,
      buffering: .init(
        buffers: .init(
          pastBufferBytes: 1024 * 1024, futureBufferBytes: 65536)))
    let raw = try await prepared.open(purpose: .prepare)
    defer { raw.driver.cancel() }
    var config = KirinoAppleWorkerConfig()
    let media = try OpenedMediaInput(raw: raw, prepared: prepared, config: &config)
    XCTAssertEqual(media.transport, .mmt)
    XCTAssertEqual(prepared.capabilities(for: raw).buffering, .unsupported(.mmtTransport))
    XCTAssertEqual(server.requests.count, 1, "the same response continues without the cache")
    await prepared.shutdown()
  }
  func testLiveBufferingRequestDoesNotDependOnDVRRegistrationTiming() async throws {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let data = try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/mmt-information.mmts"))
    let server = try HTTPFixtureServer(.persistent, body: data)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live),
      configuration: .init(maxTotalBytes: 4 * 1024 * 1024))
    let prepared = try PreparedSource(sharedLive: input, bufferingRequired: true)
    let raw = try await prepared.open(purpose: .prepare)
    var config = KirinoAppleWorkerConfig()
    let media = try OpenedMediaInput(raw: raw, prepared: prepared, config: &config)
    XCTAssertEqual(media.transport, .mmt)
    // Live DVR retains native TLV, so MMT keeps the requested buffering.
    XCTAssertEqual(prepared.capabilities(for: raw).buffering, .active)
    raw.driver.cancel()
    await raw.driver.join()
  }
}
