// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class DVRBudgetConfigurationTests: XCTestCase, @unchecked Sendable {
  func testRecommendationChangesOnlyTotalAndLeavesOriginalUnchanged() throws {
    let buffers = PlaybackBufferConfiguration(
      pastBufferBytes: 256 << 20, futureBufferBytes: 128 << 20)
    var original = DVRResourceLimits(maxTotalBytes: -1)
    original.indexEntries = 123
    original.jobs = 2
    let recommended = try original.recommended(for: buffers)
    XCTAssertEqual(original.maxTotalBytes, -1)
    XCTAssertEqual(recommended.indexBytes, original.indexBytes)
    XCTAssertEqual(recommended.indexEntries, original.indexEntries)
    XCTAssertEqual(recommended.bootstrapBytes, original.bootstrapBytes)
    XCTAssertEqual(recommended.readers, original.readers)
    XCTAssertEqual(recommended.readerBytes, original.readerBytes)
    XCTAssertEqual(recommended.jobs, original.jobs)
    XCTAssertEqual(recommended.exportPinBytes, original.exportPinBytes)
    XCTAssertEqual(recommended.writerQueueBytes, original.writerQueueBytes)
    XCTAssertEqual(recommended.snapshotBytes, original.snapshotBytes)
    var native = try DVRConfiguration(buffers: buffers, resourceLimits: recommended).native
    native.max_total_bytes = 0
    var total: UInt64 = 0
    var detail = KirinoDVRFailureDetail()
    XCTAssertEqual(kirino_dvr_recommended_total_bytes(&native, &total, &detail), KIRINO_OK)
    XCTAssertEqual(UInt64(recommended.maxTotalBytes), total)
  }

  func testExplicitCapIsPreservedAndValidated() throws {
    let limits = DVRResourceLimits(maxTotalBytes: 4 << 20)
    let configuration = DVRConfiguration(
      buffers: .init(pastBufferBytes: 188, futureBufferBytes: 0), resourceLimits: limits)
    XCTAssertEqual(configuration.resourceLimits.maxTotalBytes, 4 << 20)
    XCTAssertEqual(try configuration.native.max_total_bytes, 4 << 20)
    XCTAssertThrowsError(
      try DVRConfiguration(
        buffers: .init(pastBufferBytes: 8 << 20, futureBufferBytes: 0), resourceLimits: limits
      ).native)
  }

  func testParentConfigurationUsesRoundedNativeHistoryCapacity() throws {
    var limits = DVRResourceLimits(maxTotalBytes: 1_880_000)
    limits.indexBytes = 262144
    limits.indexEntries = 16
    limits.snapshotBytes = 262144
    limits.bootstrapBytes = 0
    limits.readers = 0
    limits.readerBytes = 0
    limits.jobs = 0
    limits.exportPinBytes = 0
    limits.writerQueueBytes = 0
    let configuration = DVRConfiguration(
      buffers: .init(pastBufferBytes: 1_880_001, futureBufferBytes: 0), resourceLimits: limits)
    var native = KirinoDVRLimits(
      max_total_bytes: 1_880_000, max_past_bytes: 1_880_001,
      max_future_bytes: 0, max_index_bytes: 262144, max_index_entries: 16,
      max_bootstrap_bytes: 0, max_readers: 0, max_reader_bytes: 0, max_jobs: 0,
      max_export_pin_bytes: 0, max_writer_queue_bytes: 0, max_snapshot_bytes: 262144)
    var handle: OpaquePointer?
    var detail = KirinoDVRFailureDetail()
    XCTAssertEqual(kirino_dvr_validate_limits(&native, &detail), KIRINO_OK)
    XCTAssertEqual(kirino_dvr_create(nil, &native, &handle, &detail), KIRINO_OK)
    defer { if let handle { kirino_dvr_release(handle) } }
    let parent = try LiveInputConfiguration(forDVR: configuration)
    XCTAssertEqual(parent.maxTotalBytes, limits.maxTotalBytes + 65536 + 262144 + 262144)
  }

  func testParentConfigurationDefersMissingHistoryRequirementsUntilCreation() throws {
    var missingIndexBytes = DVRResourceLimits()
    missingIndexBytes.indexBytes = 0
    var missingSnapshot = DVRResourceLimits()
    missingSnapshot.snapshotBytes = 0
    var missingIndexEntries = DVRResourceLimits()
    missingIndexEntries.indexEntries = 0
    for limits in [missingIndexBytes, missingSnapshot, missingIndexEntries] {
      let configuration = DVRConfiguration(
        buffers: .init(pastBufferBytes: 188, futureBufferBytes: 0), resourceLimits: limits)
      var native = try configuration.native
      XCTAssertEqual(native.max_index_bytes, UInt64(limits.indexBytes))
      XCTAssertEqual(
        native.max_index_entries,
        limits.indexEntries.map(UInt64.init) ?? KIRINO_DVR_AUTOMATIC_INDEX_ENTRIES)
      XCTAssertEqual(native.max_snapshot_bytes, UInt64(limits.snapshotBytes))
      _ = try LiveInputConfiguration(forDVR: configuration)
      var handle: OpaquePointer?
      var detail = KirinoDVRFailureDetail()
      XCTAssertEqual(kirino_dvr_validate_limits(&native, &detail), KIRINO_OK)
      XCTAssertEqual(kirino_dvr_create(nil, &native, &handle, &detail), KIRINO_INVALID_DATA)
      XCTAssertNil(handle)
      XCTAssertEqual(detail.stage, KIRINO_DVR_STAGE_CREATE)
    }
  }

  func testRecommendationRejectsNegativeAndOverflowingInputs() {
    for buffers in [
      PlaybackBufferConfiguration(pastBufferBytes: -1, futureBufferBytes: 0),
      .init(pastBufferBytes: 1, futureBufferBytes: 0),
      .init(pastBufferBytes: Int.max, futureBufferBytes: 188),
      .init(pastBufferBytes: Int.max, futureBufferBytes: 0),
    ] {
      XCTAssertThrowsError(try DVRResourceLimits().recommended(for: buffers))
    }
    for key in [
      \DVRResourceLimits.indexBytes, \.bootstrapBytes, \.readers, \.readerBytes,
      \.jobs, \.exportPinBytes, \.writerQueueBytes, \.snapshotBytes,
    ] {
      var limits = DVRResourceLimits()
      limits[keyPath: key] = -1
      XCTAssertThrowsError(
        try limits.recommended(for: .init(pastBufferBytes: 188, futureBufferBytes: 0)))
    }
    var limits = DVRResourceLimits()
    limits.indexEntries = -1
    XCTAssertThrowsError(
      try limits.recommended(for: .init(pastBufferBytes: 188, futureBufferBytes: 0)))
  }

  func testDisabledRecommendationCanBeUsedAsExplicitCap() throws {
    var limits = DVRResourceLimits(maxTotalBytes: 0)
    limits.indexBytes = 0
    limits.indexEntries = 0
    limits.bootstrapBytes = 0
    limits.readers = 0
    limits.readerBytes = 0
    limits.jobs = 0
    limits.exportPinBytes = 0
    limits.writerQueueBytes = 0
    limits.snapshotBytes = 0
    limits = try limits.recommended(for: .init(pastBufferBytes: 0, futureBufferBytes: 0))
    XCTAssertEqual(limits.maxTotalBytes, 1)
    _ = try DVRSession(
      configuration: .init(
        buffers: .init(pastBufferBytes: 0, futureBufferBytes: 0), resourceLimits: limits))
    XCTAssertEqual(DVRResourceKind.history.rawValue, KIRINO_DVR_RESOURCE_HISTORY.rawValue)
  }

  func testParentConfigurationRejectsNonpositiveQueuesAndOverflow() throws {
    let dvr = DVRConfiguration(buffers: .init(pastBufferBytes: 188, futureBufferBytes: 0))
    for value in [0, -1, Int.max] {
      XCTAssertThrowsError(try LiveInputConfiguration(forDVR: dvr, inputBufferBytes: value))
      XCTAssertThrowsError(try LiveInputConfiguration(forDVR: dvr, liveReaderBytes: value))
      XCTAssertThrowsError(try LiveInputConfiguration(forDVR: dvr, dvrIngressBytes: value))
    }
    let invalid = DVRConfiguration(buffers: .init(pastBufferBytes: -1, futureBufferBytes: 0))
    XCTAssertThrowsError(try LiveInputConfiguration(forDVR: invalid))
  }

  func testExactParentCapAdmitsDVRAndBothSubscribersOnce() async throws {
    let dvr = DVRConfiguration(buffers: .init(pastBufferBytes: 188 * 64, futureBufferBytes: 0))
    let configuration = try LiveInputConfiguration(
      forDVR: dvr, inputBufferBytes: 32768,
      liveReaderBytes: 65536, dvrIngressBytes: 131072)
    XCTAssertEqual(
      configuration.maxTotalBytes, dvr.resourceLimits.maxTotalBytes + 32768 + 65536 + 131072)
    let server = try HTTPFixtureServer(.persistentDelayed, size: 32768, initialBytes: 4096)
    defer { server.stop() }
    let input = try LiveInputSession(
      request: .init(url: server.url, kind: .live), configuration: configuration)
    var scope: NativeDVRScope? = try NativeDVRScope(configuration: dvr, input: input)
    XCTAssertNotNil(scope)
    var playback: LiveInputLease? = try await input.attach(.livePlayback)
    var capture: LiveInputLease? = try await input.attach(.captureFeed)
    inputAssertEqual(await input.statistics().reservedBytes, configuration.maxTotalBytes)
    XCTAssertEqual(server.requests.count, 1)
    await input.detach(try XCTUnwrap(playback))
    await input.detach(try XCTUnwrap(capture))
    playback = nil
    capture = nil
    inputAssertEqual(await input.statistics().reservedBytes, dvr.resourceLimits.maxTotalBytes)
    scope = nil
    inputAssertEqual(await input.statistics().reservedBytes, 0)
  }
}
