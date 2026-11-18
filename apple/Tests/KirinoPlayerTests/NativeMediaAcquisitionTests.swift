// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

private final class AcquisitionInput: InputDriver, @unchecked Sendable {
  private let lock = NSCondition()
  private let data: Data
  private var cursor = 0
  private var cancelled = false
  private var readBytes = 0
  private var reads = 0
  private var seeks: [Int64] = []
  private var completions = 0
  private var nextCapabilitiesDelay: TimeInterval?
  let requiresSeek: Bool
  let blocksSeek: Bool
  let seekable: Bool
  let seekFailure: KirinoStatus?
  let readFailure: InputFailure?
  init(
    _ data: Data, requiresSeek: Bool = false, blocksSeek: Bool = false,
    seekable: Bool = true, seekFailure: KirinoStatus? = nil, readFailure: InputFailure? = nil
  ) {
    self.data = data
    self.requiresSeek = requiresSeek
    self.blocksSeek = blocksSeek
    self.seekable = seekable
    self.seekFailure = seekFailure
    self.readFailure = readFailure
  }
  var capabilities: InputCapabilities {
    let delay = lock.withLock {
      defer { nextCapabilitiesDelay = nil }
      return nextCapabilitiesDelay
    }
    if let delay { Thread.sleep(forTimeInterval: delay) }
    return .init(finite: true, seekable: seekable, length: UInt64(data.count))
  }
  func delayNextCapabilitiesQuery(by duration: TimeInterval) {
    lock.withLock { nextCapabilitiesDelay = duration }
  }
  func open() async throws -> InputCapabilities { capabilities }
  func read(_ maximum: Int) -> InputRead {
    lock.withLock {
      if cancelled { return .failure(.cancelled) }
      if requiresSeek && seeks.isEmpty { return .failure(.notOpen) }
      reads += 1
      if let readFailure { return .failure(readFailure) }
      if cursor == data.count { return .end }
      let count = min(maximum, data.count - cursor)
      let offset = cursor
      cursor += count
      readBytes += count
      return .bytes(data.subdata(in: offset..<cursor), offset: UInt64(offset))
    }
  }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    lock.withLock {
      guard seekable else { return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1) }
      if let seekFailure { return .init(status: seekFailure, actual_offset: -1) }
      if blocksSeek {
        while !cancelled { lock.wait() }
        return .init(status: KIRINO_CANCELLED, actual_offset: -1)
      }
      guard
        let target = inputSeekPosition(
          offset, whence: whence,
          cursor: UInt64(cursor), length: UInt64(data.count))
      else {
        return .init(status: KIRINO_INVALID_DATA, actual_offset: -1)
      }
      cursor = Int(target)
      seeks.append(Int64(target))
      return .init(status: KIRINO_OK, actual_offset: Int64(target))
    }
  }
  func cancel() {
    lock.withLock {
      cancelled = true
      lock.broadcast()
    }
  }
  func complete() { lock.withLock { completions += 1 } }
  var snapshot: (bytes: Int, reads: Int, seeks: [Int64], completions: Int) {
    lock.withLock { (readBytes, reads, seeks, completions) }
  }
}

private final class RetainDelaySource {
  let base: KirinoSource
  var delay: TimeInterval = 0
  init(_ base: KirinoSource) { self.base = base }
  var source: KirinoSource {
    .init(
      context: Unmanaged.passUnretained(self).toOpaque(),
      info: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        return value.base.info!(value.base.context)
      },
      read: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        return value.base.read!(value.base.context, $1, $2)
      },
      seek: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        return value.base.seek!(value.base.context, $1, $2)
      },
      cancel: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        value.base.cancel!(value.base.context)
      },
      retain: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        if value.delay > 0 { Thread.sleep(forTimeInterval: value.delay) }
        value.base.retain!(value.base.context)
      },
      release: {
        let value = Unmanaged<RetainDelaySource>.fromOpaque($0!).takeUnretainedValue()
        value.base.release!(value.base.context)
      })
  }
}

final class NativeMediaAcquisitionTests: XCTestCase, @unchecked Sendable {
  private func fixture(_ name: String = "mpeg2-mono.ts") throws -> Data {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    return try Data(
      contentsOf: root.appendingPathComponent(".local/fixtures/\(name)"), options: .mappedIfSafe)
  }
  private func config(_ input: AcquisitionInput) -> KirinoAppleWorkerConfig {
    var value = KirinoAppleWorkerConfig()
    value.initialization_context = Unmanaged.passUnretained(input).toOpaque()
    value.initialization_complete = {
      Unmanaged<AcquisitionInput>.fromOpaque($0!).takeUnretainedValue().complete()
    }
    return value
  }
  func testClassificationCountsPhysicalReadsAndDefersCompletion() async throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    let owned = try XCTUnwrap(acquired)
    var info = KirinoAppleOpenInputInfo()
    kirino_apple_open_input_info(owned, &info)
    XCTAssertEqual(info.input.source.value, identity.id.value)
    XCTAssertEqual(info.input.inner, KIRINO_INNER_TS)
    XCTAssertEqual(info.input_bytes, UInt64(input.snapshot.bytes))
    XCTAssertGreaterThan(info.input_bytes, 0)
    XCTAssertGreaterThan(info.remaining_prepare_milliseconds, 0)
    XCTAssertEqual(input.snapshot.completions, 0)
    kirino_apple_open_input_destroy(owned)
    XCTAssertEqual(input.snapshot.completions, 1)
    withExtendedLifetime(native) {}
  }
  func testInvalidSelectorRefusesBeforeRead() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.demux.selection.kind = 99
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report),
      KIRINO_INVALID_DATA)
    XCTAssertNil(acquired)
    XCTAssertEqual(input.snapshot.reads, 0)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testFiniteUnknownInputKeepsEOFReportAndReleasesInitialization() throws {
    let input = AcquisitionInput(Data([1, 2, 3]))
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report),
      KIRINO_UNSUPPORTED)
    XCTAssertNil(acquired)
    XCTAssertEqual(report.input.source.value, identity.id.value)
    XCTAssertEqual(report.input.observed_bytes, 3)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_EOF)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testDeferredByteSeekPositionsBeforeClassification() throws {
    let input = AcquisitionInput(try fixture(), requiresSeek: true)
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    request.initialize_at_byte_seek = true
    request.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
    request.seek_target.physical_byte = 188 * 100
    request.demux.max_recovery_bytes = 188 * 5
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    let owned = try XCTUnwrap(acquired)
    defer { kirino_apple_open_input_destroy(owned) }
    let seek = try XCTUnwrap(input.snapshot.seeks.first)
    XCTAssertGreaterThan(seek, 0)
    XCTAssertEqual(input.snapshot.seeks.count, 1)
    XCTAssertEqual(report.input.observed_begin, UInt64(seek))
    XCTAssertEqual(report.input.inner, KIRINO_INNER_TS)
  }
  func testWorkerAdoptsOneMeterAndCompletesInitializationOnce() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    var before = KirinoAppleOpenInputInfo()
    kirino_apple_open_input_info(acquired, &before)
    request.max_video_packet_bytes = Int.max
    request.initialization_context = nil
    request.initialization_complete = nil
    var worker: OpaquePointer?
    var failure = KirinoAppleFailureDetail()
    XCTAssertEqual(
      kirino_apple_worker_open_prepared(&acquired, nil, nil, nil, &worker, &report, &failure),
      KIRINO_OK)
    XCTAssertNil(acquired)
    let owned = try XCTUnwrap(worker)
    var observed = KirinoInputInfo()
    kirino_apple_worker_input_info(owned, &observed)
    XCTAssertEqual(observed.source.value, identity.id.value)
    XCTAssertEqual(observed.read_count, before.input.read_count)
    var demand = KirinoAppleDemand(audio: false, video: false, position: .init())
    var step = KirinoAppleStepView()
    _ = kirino_apple_worker_step(owned, &demand, &step)
    XCTAssertEqual(step.input_bytes, UInt64(input.snapshot.bytes))
    XCTAssertGreaterThanOrEqual(step.input_bytes, before.input_bytes)
    XCTAssertEqual(input.snapshot.completions, 1)
    kirino_apple_worker_destroy(owned)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testWrongObserverSourceRefusesBeforeFurtherReadsAndConsumesInput() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    let reads = input.snapshot.reads
    let other = try NativeAnalysis(identity: SourceIdentity(), transport: .ts, service: .automatic)
    var worker: OpaquePointer?
    var failure = KirinoAppleFailureDetail()
    XCTAssertEqual(
      kirino_apple_worker_open_prepared(
        &acquired, other.handle, nil, nil,
        &worker, &report, &failure), KIRINO_SOURCE_CHANGED)
    XCTAssertNil(acquired)
    XCTAssertNil(worker)
    XCTAssertEqual(input.snapshot.reads, reads)
    XCTAssertEqual(input.snapshot.completions, 1)
    XCTAssertEqual(failure.primary_status, KIRINO_SOURCE_CHANGED)
  }
  func testConsumeWithDelayedCapabilitiesKeepsThePreparationDeadline() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.demux.max_prepare_milliseconds = 100
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    input.delayNextCapabilitiesQuery(by: 0.15)
    var worker: OpaquePointer?
    var failure = KirinoAppleFailureDetail()
    let status = kirino_apple_worker_open_prepared(
      &acquired, nil, nil, nil, &worker, &report, &failure)
    if let worker { kirino_apple_worker_destroy(worker) }
    XCTAssertEqual(status, KIRINO_LIMIT)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_DEADLINE)
    XCTAssertNil(acquired)
    XCTAssertNil(worker)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testPreparationDeadlineCancelsBlockedPositioning() throws {
    let input = AcquisitionInput(try fixture(), requiresSeek: true, blocksSeek: true)
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    request.initialize_at_byte_seek = true
    request.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
    request.seek_target.physical_byte = 188 * 100
    request.demux.max_recovery_bytes = 188 * 5
    request.demux.max_prepare_milliseconds = 50
    let fallback = DispatchWorkItem { input.cancel() }
    DispatchQueue.global().asyncAfter(deadline: .now() + 0.3, execute: fallback)
    defer { fallback.cancel() }
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    let status = kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report)
    if let acquired { kirino_apple_open_input_destroy(acquired) }
    XCTAssertEqual(status, KIRINO_LIMIT)
    XCTAssertNil(acquired)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_DEADLINE)
    XCTAssertEqual(input.snapshot.reads, 0)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testDefaultPreparationAdmitsAServiceAfterEightMiB() throws {
    let null = Data([0x47, 0x1f, 0xff, 0x10] + Array(repeating: UInt8(255), count: 184))
    var data = Data()
    for _ in 0..<(9 * 1024 * 1024 / 188) { data.append(null) }
    data.append(try fixture())
    for explicitLimit in [UInt64(0), UInt64(8 * 1024 * 1024)] {
      let input = AcquisitionInput(data, seekable: false)
      let native = try NativeInput(input)
      var source = native.source
      defer { withExtendedLifetime(native) {} }
      let identity = try SourceIdentity()
      var request = config(input)
      request.demux.max_prepare_bytes = explicitLimit
      var acquired: OpaquePointer?
      var report = KirinoDemuxOpenInfo()
      XCTAssertEqual(
        kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
      var worker: OpaquePointer?
      let status = kirino_apple_worker_open_prepared(
        &acquired, nil, nil, nil, &worker, &report, nil)
      defer { if let worker { kirino_apple_worker_destroy(worker) } }
      if explicitLimit == 0 {
        XCTAssertEqual(
          status, KIRINO_OK, "physical bytes \(input.snapshot.bytes), seeks \(input.snapshot.seeks)"
        )
        XCTAssertNotNil(worker)
        XCTAssertGreaterThan(input.snapshot.bytes, 8 * 1024 * 1024)
      } else {
        XCTAssertEqual(status, KIRINO_LIMIT)
        XCTAssertNil(worker)
        XCTAssertEqual(input.snapshot.bytes, 8 * 1024 * 1024)
      }
    }
  }
  func testAbandonedAcquisitionRetainsItsSourceUntilFinalRelease() throws {
    var input: AcquisitionInput? = AcquisitionInput(try fixture())
    weak var weakInput = input
    var native: NativeInput? = try NativeInput(input!)
    var source = native!.source
    let identity = try SourceIdentity()
    var request = config(input!)
    var acquired: OpaquePointer?
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, nil), KIRINO_OK)
    withExtendedLifetime(native) {}
    native = nil
    input = nil
    XCTAssertNotNil(weakInput)
    kirino_apple_open_input_destroy(acquired)
    XCTAssertNil(weakInput)
  }
  func testCancellationWhilePausedPreventsWorkerActivation() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, nil), KIRINO_OK)
    input.cancel()
    var worker: OpaquePointer?
    var failure = KirinoAppleFailureDetail()
    let status = kirino_apple_worker_open_prepared(&acquired, nil, nil, nil, &worker, nil, &failure)
    defer { if let worker { kirino_apple_worker_destroy(worker) } }
    XCTAssertEqual(status, KIRINO_CANCELLED)
    XCTAssertNil(acquired)
    XCTAssertNil(worker)
    XCTAssertEqual(failure.primary_status, KIRINO_CANCELLED)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testDeadlineWhilePausedRefusesWithoutReadingAndKeepsSelectionEvidence() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.demux.max_prepare_milliseconds = 100
    var acquired: OpaquePointer?
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, nil), KIRINO_OK)
    let reads = input.snapshot.reads
    Thread.sleep(forTimeInterval: 0.15)
    var worker: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    let status = kirino_apple_worker_open_prepared(&acquired, nil, nil, nil, &worker, &report, nil)
    defer { if let worker { kirino_apple_worker_destroy(worker) } }
    XCTAssertEqual(status, KIRINO_LIMIT)
    XCTAssertNil(acquired)
    XCTAssertNil(worker)
    XCTAssertEqual(input.snapshot.reads, reads)
    XCTAssertEqual(input.snapshot.completions, 1)
    XCTAssertEqual(report.input.source.value, identity.id.value)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_DEADLINE)
    XCTAssertEqual(report.selection.observation.source.value, identity.id.value)
    XCTAssertEqual(report.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL)
    XCTAssertEqual(report.selection.selected_service.value, 0)
  }
  func testMMTClassificationPreservesTheReceivedTransport() throws {
    let data: Data
    if let path = ProcessInfo.processInfo.environment["KIRINO_MMT_FIXTURE"] {
      data = try Data(contentsOf: URL(fileURLWithPath: path), options: .mappedIfSafe)
    } else {
      data = try fixture("mmt-information.mmts")
    }
    let input = AcquisitionInput(data)
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_OK)
    let owned = try XCTUnwrap(acquired)
    defer { kirino_apple_open_input_destroy(owned) }
    var info = KirinoAppleOpenInputInfo()
    kirino_apple_open_input_info(owned, &info)
    XCTAssertEqual(info.input.outer, KIRINO_OUTER_TLV)
    XCTAssertEqual(info.input.inner, KIRINO_INNER_MMT)
    XCTAssertEqual(info.input.source.value, identity.id.value)
    XCTAssertEqual(info.input_bytes, UInt64(input.snapshot.bytes))
    XCTAssertEqual(report.selection.acquisition.state, KIRINO_ACQUISITION_PARTIAL)
    XCTAssertEqual(report.selection.selected_service.value, 0)
  }
  func testPositioningResourceLimitDoesNotClaimDeadlineExpiry() throws {
    let input = AcquisitionInput(try fixture(), seekFailure: KIRINO_LIMIT)
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    request.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    request.initialize_at_byte_seek = true
    request.seek_target.kind = KIRINO_APPLE_SEEK_PHYSICAL_BYTE
    request.seek_target.physical_byte = 188 * 100
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_LIMIT)
    XCTAssertNil(acquired)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_NONE)
    XCTAssertEqual(input.snapshot.reads, 0)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testInitialRetainDeadlineReportsItsActualCause() throws {
    let input = AcquisitionInput(try fixture())
    let native = try NativeInput(input)
    let delayed = RetainDelaySource(native.source)
    delayed.delay = 0.15
    defer { withExtendedLifetime((native, delayed)) {} }
    var source = delayed.source
    let identity = try SourceIdentity()
    var request = config(input)
    request.demux.max_prepare_milliseconds = 100
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_LIMIT)
    XCTAssertNil(acquired)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_DEADLINE)
    XCTAssertEqual(input.snapshot.reads, 0)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
  func testMediaClassificationWaitsForDelayedContextWithinThePreparationBound() throws {
    let complete = try fixture("mmt-information.mmts")
    XCTAssertEqual(complete[1], 3)
    XCTAssertEqual(complete[6], 0x60)
    let length = (Int(complete[2]) << 8) | Int(complete[3])
    var continuation = Data(complete.prefix(6))
    continuation.append(0x61)
    continuation.append(complete.subdata(in: 49..<(length + 4)))
    continuation[2] = UInt8((continuation.count - 4) >> 8)
    continuation[3] = UInt8((continuation.count - 4) & 255)
    var wire = Data()
    while wire.count < 320 * 1024 { wire.append(continuation) }
    wire.append(complete)
    for limit in [UInt64(0), UInt64(256 * 1024)] {
      let input = AcquisitionInput(wire)
      let native = try NativeInput(input)
      var source = native.source
      defer { withExtendedLifetime(native) {} }
      let identity = try SourceIdentity()
      var request = config(input)
      request.demux.max_prepare_bytes = limit
      var acquired: OpaquePointer?
      var report = KirinoDemuxOpenInfo()
      let status = kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report)
      defer { if let acquired { kirino_apple_open_input_destroy(acquired) } }
      if limit == 0 {
        XCTAssertEqual(status, KIRINO_OK)
        XCTAssertNotNil(acquired)
        XCTAssertEqual(report.input.inner, KIRINO_INNER_MMT)
        XCTAssertGreaterThan(input.snapshot.bytes, 256 * 1024)
      } else {
        XCTAssertEqual(status, KIRINO_LIMIT)
        XCTAssertNil(acquired)
        XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_BYTE_LIMIT)
        XCTAssertEqual(input.snapshot.bytes, 256 * 1024)
      }
    }
  }
  func testSourceReadResourceLimitKeepsAnUnspecifiedCause() throws {
    let input = AcquisitionInput(try fixture(), readFailure: .resourceLimit)
    let native = try NativeInput(input)
    var source = native.source
    defer { withExtendedLifetime(native) {} }
    let identity = try SourceIdentity()
    var request = config(input)
    var acquired: OpaquePointer?
    var report = KirinoDemuxOpenInfo()
    XCTAssertEqual(
      kirino_apple_open_input(&source, identity.handle, &request, &acquired, &report), KIRINO_LIMIT)
    XCTAssertNil(acquired)
    XCTAssertEqual(report.input.end_reason, KIRINO_INPUT_END_NONE)
    XCTAssertEqual(input.snapshot.reads, 1)
    XCTAssertEqual(input.snapshot.completions, 1)
  }
}
