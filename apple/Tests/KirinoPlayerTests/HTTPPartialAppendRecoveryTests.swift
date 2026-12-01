// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

private final class PartialAppendGate: @unchecked Sendable {
  let prefix = DispatchSemaphore(value: 0)
  let release = DispatchSemaphore(value: 0)
  let delivered = DispatchSemaphore(value: 0)
  let probed = DispatchSemaphore(value: 0)
  let readFinished = DispatchSemaphore(value: 0)
  private let lock = NSLock()
  private var cancellations = 0
  private var barrierExpired = false
  func partial(_ consumed: Int, _ total: Int) {
    guard consumed == 4096, consumed < total else { return }
    prefix.signal()
    if release.wait(timeout: .now() + 3) != .success {
      lock.withLock { barrierExpired = true }
    }
  }
  func cancelled() { lock.withLock { cancellations += 1 } }
  var cancellationCount: Int { lock.withLock { cancellations } }
  var timedOut: Bool { lock.withLock { barrierExpired } }
  func awaitSignal(_ semaphore: DispatchSemaphore) -> Bool {
    semaphore.wait(timeout: .now() + 2) == .success
  }
}

final class HTTPPartialAppendRecoveryTests: XCTestCase {
  func testPartialAppendRejectsRecoveryThenReportsExactCommittedFrontier() throws {
    let gate = PartialAppendGate()
    let adapter = HTTPPartialAppendTestAdapter(
      capacity: 4096, expectedBytes: 16384,
      partial: { gate.partial($0, $1) }, cancelledTask: { gate.cancelled() })
    defer {
      gate.release.signal()
      adapter.cancel()
    }
    let bytes = Data((0..<8192).map { UInt8($0 % 251) })
    adapter.deliver(bytes) { gate.delivered.signal() }
    guard gate.awaitSignal(gate.prefix) else { return XCTFail("prefix barrier not reached") }
    guard case .bytes(let prefix, let offset) = adapter.read(4096) else {
      return XCTFail("expected committed prefix")
    }
    XCTAssertEqual(offset, 0)
    XCTAssertEqual(prefix.count, 4096)
    DispatchQueue.global().async {
      _ = adapter.read(
        4096,
        whileWaiting: {
          adapter.probeExpiredStall()
          gate.probed.signal()
          adapter.interruptRead()
        })
      gate.readFinished.signal()
    }
    guard gate.awaitSignal(gate.probed) else { return XCTFail("waiting callback did not probe") }
    guard gate.awaitSignal(gate.readFinished) else { return XCTFail("waiting read did not finish") }
    XCTAssertEqual(gate.cancellationCount, 0, "appending must reject expired recovery")
    gate.release.signal()
    guard case .bytes(let suffix, let nextOffset) = adapter.read(4096) else {
      return XCTFail("expected remaining committed bytes")
    }
    XCTAssertEqual(nextOffset, 4096)
    guard gate.awaitSignal(gate.delivered) else { return XCTFail("delegate did not finish") }
    XCTAssertFalse(gate.timedOut)
    let received = prefix + suffix
    XCTAssertEqual(received, bytes)
    adapter.probeExpiredStall()
    XCTAssertEqual(gate.cancellationCount, 1, "idle transfer now eligible")
    let completion = adapter.finish()
    XCTAssertEqual(completion.accepted, 8192, "successor Range frontier, not partial prefix0/4096")
    XCTAssertFalse(completion.cancelled)
  }

  func testCancelWinsWhileDelegateIsHeldAfterPrefixCommit() throws {
    let gate = PartialAppendGate()
    let adapter = HTTPPartialAppendTestAdapter(
      capacity: 4096, expectedBytes: 16384,
      partial: { gate.partial($0, $1) }, cancelledTask: { gate.cancelled() })
    defer {
      gate.release.signal()
      adapter.cancel()
    }
    adapter.deliver(Data(repeating: 0x5a, count: 8192)) { gate.delivered.signal() }
    guard gate.awaitSignal(gate.prefix) else { return XCTFail("prefix barrier not reached") }
    adapter.cancel()
    gate.release.signal()
    guard gate.awaitSignal(gate.delivered) else { return XCTFail("delegate did not finish") }
    XCTAssertFalse(gate.timedOut)
    let cancellations = gate.cancellationCount
    adapter.probeExpiredStall()
    XCTAssertEqual(
      gate.cancellationCount, cancellations, "cancelled transfer must not request recovery")
    let completion = adapter.finish()
    XCTAssertTrue(completion.cancelled)
    XCTAssertNil(completion.accepted)
    guard case .failure(.cancelled) = adapter.read(4096) else {
      return XCTFail("cancelled buffer must not deliver stale prefix")
    }
  }
}
