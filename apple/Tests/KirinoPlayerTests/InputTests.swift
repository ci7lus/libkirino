// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class InputTests: XCTestCase, @unchecked Sendable {
  func testFiniteContextKeepsIndependentReaderCursorsAndCancellation() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let context = try PlaybackSourceContext(.file(url))
    let a = try PreparedSource(context)
    let b = try PreparedSource(context)
    let first = try await a.open(purpose: .prepare)
    let second = try await b.open(purpose: .prepare)
    defer {
      first.driver.cancel()
      second.driver.cancel()
    }
    XCTAssertEqual(first.sourceID, second.sourceID)
    XCTAssertNotEqual(first.observation, second.observation)
    XCTAssertEqual(first.connection, 1)
    XCTAssertEqual(second.connection, 1)
    XCTAssertEqual(first.driver.read(1), .bytes(Data([1]), offset: 0))
    XCTAssertEqual(second.driver.read(2), .bytes(Data([1, 2]), offset: 0))
    first.driver.cancel()
    XCTAssertEqual(second.driver.read(1), .bytes(Data([3]), offset: 2))
  }
  func testContextKeepsTheFirstFileWitnessAcrossAnalysisAndPreparation() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let source = try PlaybackSourceContext(.file(url))
    let first = try await AnalysisRunner.run(source: source, request: .init(information: .input))
    try Data([4, 5, 6]).write(to: url)
    try FileManager.default.setAttributes(
      [.modificationDate: Date(timeIntervalSinceNow: 2)], ofItemAtPath: url.path)
    do {
      let opened = try await PreparedSource(source).open(purpose: .prepare)
      opened.driver.cancel()
      XCTFail("Changed file reused the analyzed source")
    } catch { XCTAssertEqual(error as? InputFailure, .sourceChanged) }
    let another = try PlaybackSourceContext(.file(url))
    let prepared = try PreparedSource(another)
    let opened = try await prepared.open(purpose: .prepare)
    opened.driver.cancel()
    XCTAssertNotEqual(opened.sourceID, first.format.sourceID)
  }
  func testDurationReaderPreservesPrimaryCapabilities() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let prepared = try PreparedSource(PlaybackSourceContext(.file(url)))
    let primary = try await prepared.open(purpose: .prepare)
    defer { primary.driver.cancel() }
    var format = KirinoInputInfo()
    format.source.value = primary.sourceID.value
    format.state = KIRINO_INPUT_IDENTIFIED
    format.inner = KIRINO_INNER_TS
    let before = prepared.capabilities(for: primary, format: format)
    let probe = try await prepared.open(purpose: .durationProbe)
    defer { probe.driver.cancel() }
    inputAssertEqual(primary.sourceID, probe.sourceID)
    XCTAssertNotEqual(primary.observation.acquisitionEpoch, probe.observation.acquisitionEpoch)
    inputAssertEqual(prepared.capabilities(for: primary), before)
    _ = prepared.capabilities(for: probe)
    inputAssertEqual(prepared.capabilities(for: primary), before)
  }
  func testPreparedRejectsSameLengthFileModification() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let prepared = try PreparedSource(PlaybackSourceContext(.file(url)))
    let initial = try await prepared.open(purpose: .prepare)
    initial.driver.cancel()
    try Data([4, 5, 6]).write(to: url)
    try FileManager.default.setAttributes(
      [.modificationDate: Date(timeIntervalSinceNow: 2)], ofItemAtPath: url.path)
    do {
      let changed = try await prepared.open(purpose: .recordingSeek)
      changed.driver.cancel()
      XCTFail("same-length replacement accepted")
    } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
  }
  func testPreparedFileEvidenceAndCapabilities() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try Data([1, 2, 3]).write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    let prepared = try PreparedSource(PlaybackSourceContext(.file(url)))
    let initial = try await prepared.open(purpose: .prepare)
    let before = prepared.capabilities(for: initial)
    inputAssertEqual(before.byteLength, 3)
    inputAssertEqual(before.byteSeek, .available)
    inputAssertEqual(before.timeSeek, .unknown)
    XCTAssertNil(before.knownTimeRange)
    var format = KirinoInputInfo()
    format.source.value = initial.sourceID.value
    format.state = KIRINO_INPUT_IDENTIFIED
    format.outer = KIRINO_OUTER_TS188
    format.inner = KIRINO_INNER_TS
    let identified = prepared.capabilities(for: initial, format: format)
    inputAssertEqual(identified.timeSeek, .available)
    inputAssertTrue(identified.revision > before.revision)
    XCTAssertNil(identified.knownTimeRange)
    initial.driver.cancel()
    try Data([4, 5, 6, 7]).write(to: url, options: .atomic)
    do {
      let changed = try await prepared.open(purpose: .recordingSeek)
      changed.driver.cancel()
      XCTFail("replaced file accepted")
    } catch { inputAssertEqual(error as? InputFailure, .sourceChanged) }
  }
  func testFileReadSeekAndOwnedCallbackContext() async throws {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let bytes = Data((0..<513).map { UInt8($0 % 251) })
    try bytes.write(to: url)
    defer { try? FileManager.default.removeItem(at: url) }
    var input: FileInput? = FileInput(url: url)
    weak var owner = input
    let capabilities = try await input!.open()
    inputAssertEqual(capabilities, InputCapabilities(finite: true, seekable: true, length: 513))
    var native: NativeInput? = try NativeInput(input!)
    let callbacks = InputCallbacks(native!.source)
    let source = callbacks.source
    source.retain!(source.context)
    input = nil
    native = nil
    XCTAssertNotNil(owner)
    let result: (KirinoReadResult, [UInt8]) = await withCheckedContinuation { continuation in
      DispatchQueue.global().async {
        let source = callbacks.source
        var storage = [UInt8](repeating: 0, count: 20)
        let result = storage.withUnsafeMutableBufferPointer {
          source.read!(source.context, $0.baseAddress, $0.count)
        }
        continuation.resume(returning: (result, storage))
      }
    }
    inputAssertEqual(result.0.status, KIRINO_OK)
    inputAssertEqual(result.0.count, 20)
    inputAssertEqual(result.0.physical_offset, 0)
    inputAssertEqual(result.1, Array(bytes.prefix(20)))
    inputAssertEqual(source.seek!(source.context, -3, KIRINO_SEEK_END).actual_offset, 510)
    var tail = [UInt8](repeating: 0, count: 20)
    let tailResult = tail.withUnsafeMutableBufferPointer {
      source.read!(source.context, $0.baseAddress, $0.count)
    }
    inputAssertEqual(tailResult.status, KIRINO_OK)
    inputAssertEqual(tailResult.count, 3)
    inputAssertEqual(Array(tail.prefix(3)), Array(bytes.suffix(3)))
    let end = tail.withUnsafeMutableBufferPointer {
      source.read!(source.context, $0.baseAddress, $0.count)
    }
    inputAssertEqual(end.status, KIRINO_END)
    source.cancel!(source.context)
    let cancelled = tail.withUnsafeMutableBufferPointer {
      source.read!(source.context, $0.baseAddress, $0.count)
    }
    inputAssertEqual(cancelled.status, KIRINO_CANCELLED)
    source.release!(source.context)
    XCTAssertNil(owner)
    owner = nil
  }

  func testBufferFullSuspendsProducerAndCancelWakesBothSides() async {
    let buffer = InputBuffer(capacity: 4, offset: 20)
    inputAssertTrue(await buffer.append(Data([1, 2, 3, 4])))
    let started = expectation(description: "producer started")
    let producer = Task {
      started.fulfill()
      return await buffer.append(Data([5]))
    }
    await fulfillment(of: [started], timeout: 2)
    inputAssertEqual(buffer.peakBytes, 4)
    inputAssertEqual(buffer.read(2), .bytes(Data([1, 2]), offset: 20))
    inputAssertTrue(await producer.value)
    buffer.finish(.ioError)
    inputAssertEqual(buffer.read(8), .bytes(Data([3, 4, 5]), offset: 22))
    inputAssertEqual(buffer.read(8), .failure(.ioError))

    let empty = InputBuffer(capacity: 4)
    let read = Task {
      await withCheckedContinuation { continuation in
        DispatchQueue.global().async { continuation.resume(returning: empty.read(4)) }
      }
    }
    empty.cancel()
    inputAssertEqual(await read.value, .failure(.cancelled))
    inputAssertFalse(await empty.append(Data([1])))
    XCTAssertLessThanOrEqual(buffer.peakBytes, 4)

    let full = InputBuffer(capacity: 1)
    inputAssertTrue(await full.append(Data([1])))
    let blocked = Task { await full.append(Data([2])) }
    full.cancel()
    inputAssertFalse(await blocked.value)
    inputAssertEqual(full.read(1), .failure(.cancelled))
  }

  func testFileRejectsMissingAndCancelledOpen() async {
    let input = FileInput(url: URL(fileURLWithPath: "/nonexistent/kirino-input"))
    do {
      _ = try await input.open()
      XCTFail("missing file accepted")
    } catch { inputAssertEqual(error as? InputFailure, .ioError) }
    let cancelled = FileInput(url: URL(fileURLWithPath: "/dev/null"))
    cancelled.cancel()
    do {
      _ = try await cancelled.open()
      XCTFail("cancelled open accepted")
    } catch { inputAssertEqual(error as? InputFailure, .cancelled) }
  }
}
