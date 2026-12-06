// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge
import XCTest

@testable import KirinoPlayer

final class CommercialProbeReaderTests: XCTestCase {
  private actor Headers {
    var calls = 0
    func refresh() async -> [String: String] {
      XCTAssertGreaterThanOrEqual(Task.currentPriority, .userInitiated)
      await Task.yield()
      XCTAssertGreaterThanOrEqual(Task.currentPriority, .userInitiated)
      calls += 1
      return ["X-Probe-Generation": String(calls)]
    }
  }

  // Match the walk's blocking C reader without blocking a cooperative thread.
  private static func read(_ reader: CommercialProbeReader, offset: UInt64 = 0) async -> (
    KirinoStatus, Data
  ) {
    await withCheckedContinuation { continuation in
      read(reader, offset: offset) { continuation.resume(returning: ($0, $1)) }
    }
  }

  private static func read(
    _ reader: CommercialProbeReader, offset: UInt64 = 0,
    completion: @escaping @Sendable (KirinoStatus, Data) -> Void
  ) {
    DispatchQueue.global(qos: .userInitiated).async {
      var bytes = [UInt8](repeating: 0, count: 16)
      var received = 0
      let status = bytes.withUnsafeMutableBufferPointer {
        reader.read(offset: offset, count: $0.count, out: $0.baseAddress!, received: &received)
      }
      completion(status, Data(bytes.prefix(received)))
    }
  }

  func testRefreshesHeadersAtWalkPriorityForEveryRange() async throws {
    let server = try HTTPFixtureServer(.range, size: 64)
    defer { server.stop() }
    let headers = Headers()
    let request = HTTPRequest(url: server.url, kind: .recording) { await headers.refresh() }
    let reader = try XCTUnwrap(CommercialProbeReader(source: .http(request), length: 64))
    defer { reader.close() }

    for offset in [UInt64(0), 16] {
      let (status, data) = await Self.read(reader, offset: offset)
      XCTAssertEqual(status, KIRINO_OK)
      XCTAssertEqual(data, server.body.subdata(in: Int(offset)..<(Int(offset) + 16)))
    }
    let requests = server.requests
    XCTAssertEqual(requests.count, 2)
    for (index, request) in requests.enumerated() {
      XCTAssertTrue(request.lowercased().contains("x-probe-generation: \(index + 1)\r\n"))
    }
  }

  func testCancellationReturnsWhileHeaderRefreshIsSuspended() async throws {
    let server = try HTTPFixtureServer(.range, size: 64)
    defer { server.stop() }
    let started = expectation(description: "header refresh started")
    let refreshed = expectation(description: "header refresh finished")
    let finished = expectation(description: "read cancelled")
    let gate = AsyncStream<Void>.makeStream()
    defer { gate.continuation.finish() }
    let request = HTTPRequest(url: server.url, kind: .recording) {
      started.fulfill()
      for await _ in gate.stream { break }
      refreshed.fulfill()
      return [:]
    }
    let reader = try XCTUnwrap(CommercialProbeReader(source: .http(request), length: 64))
    defer { reader.close() }
    Self.read(reader) { status, _ in
      XCTAssertEqual(status, KIRINO_CANCELLED)
      finished.fulfill()
    }
    await fulfillment(of: [started], timeout: 5)
    reader.cancel()
    await fulfillment(of: [finished], timeout: 2)
    gate.continuation.yield(())
    await fulfillment(of: [refreshed], timeout: 5)
    XCTAssertTrue(server.requests.isEmpty)
  }
}
