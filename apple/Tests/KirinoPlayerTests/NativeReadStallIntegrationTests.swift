// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class NativeReadStallIntegrationTests: XCTestCase, @unchecked Sendable {
  private struct Result: Sendable {
    var status: KirinoStatus
    var end: KirinoInputEnd
    var bytes: Data
  }
  private func run(recover: Bool) async throws -> (Result, Data, [String]) {
    // An unrecognized prefix keeps the probe waiting for valid TS framing.
    let packet = Data([0x47, 0x1f, 0xff, 0x10] + Array(repeating: UInt8(0xff), count: 184))
    let body = (0..<64).reduce(into: Data(repeating: 0, count: 4096)) { bytes, _ in
      bytes.append(packet)
    }
    let server = try HTTPFixtureServer(.rangeDelayed, body: body, initialBytes: 4096)
    defer { server.stop() }
    let input = HTTPInput(
      request: .init(url: server.url, kind: .recording), capacity: 4096,
      readStallRecoveryDelay: recover ? .milliseconds(100) : nil)
    defer { input.cancel() }
    _ = try await input.open()
    let native = try NativeInput(input)
    // Model existing MediaWorker service pump; deliberately no new native API.
    native.whileWaiting = {}
    let releasing = Task {
      if recover {
        let deadline = ContinuousClock.now + .seconds(2)
        while server.requests.count < 2, ContinuousClock.now < deadline {
          try? await Task.sleep(for: .milliseconds(1))
        }
      } else {
        // Negative control: later data must not reopen expired native input.
        try? await Task.sleep(for: .milliseconds(650))
      }
      server.releaseDelayedBodies()
    }
    let result = await Task.detached {
      var source = native.source
      var config = KirinoInputConfig()
      config.max_probe_milliseconds = 500
      config.max_probe_bytes = 1 << 20
      config.max_probe_reads = 4096
      config.max_retained_bytes = 1 << 20
      var handle: OpaquePointer?
      let created = kirino_input_create(&source, &config, &handle)
      guard created == KIRINO_OK, let handle else {
        return Result(status: created, end: KIRINO_INPUT_END_NONE, bytes: Data())
      }
      defer { kirino_input_release(handle) }
      let status = kirino_input_probe(handle)
      var info = KirinoInputInfo()
      kirino_input_info(handle, &info)
      guard status == KIRINO_OK else {
        return Result(status: status, end: info.end_reason, bytes: Data())
      }
      // Probe owns/replays consumed bytes. Reading its source checks exact
      // end-to-end byte continuity, not just HTTP producer counters.
      let replay = kirino_input_source(handle)
      var bytes = Data()
      var storage = [UInt8](repeating: 0, count: 4096)
      while true {
        let read = storage.withUnsafeMutableBufferPointer {
          replay.read!(replay.context, $0.baseAddress, $0.count)
        }
        if read.status == KIRINO_END { break }
        guard read.status == KIRINO_OK, read.count > 0,
          read.physical_offset == UInt64(bytes.count)
        else {
          return Result(status: read.status, end: info.end_reason, bytes: bytes)
        }
        bytes.append(contentsOf: storage.prefix(Int(read.count)))
      }
      return Result(status: status, end: info.end_reason, bytes: bytes)
    }.value
    await releasing.value
    return (result, body, server.requests)
  }
  func testRangeRecoveryPrecedesNativeDeadlineAndPreservesAllBytes() async throws {
    let (result, body, requests) = try await run(recover: true)
    XCTAssertEqual(result.status, KIRINO_OK)
    XCTAssertEqual(result.bytes, body)
    XCTAssertEqual(requests.count, 2)
    XCTAssertTrue(requests.last?.lowercased().contains("range: bytes=4096-\r\n") == true)
  }
  func testWithoutRecoverySameStallExpiresNativeDeadline() async throws {
    let (result, _, requests) = try await run(recover: false)
    XCTAssertEqual(result.status, KIRINO_LIMIT)
    XCTAssertEqual(result.end, KIRINO_INPUT_END_DEADLINE)
    XCTAssertEqual(requests.count, 1)
  }
}
