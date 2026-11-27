// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class InputBufferTests: XCTestCase, @unchecked Sendable {
  func testPlaybackOverflowRemainsIdentifiableAfterCancellation() {
    let queue = InputBuffer(capacity: 8, overflow: .stopReader)
    XCTAssertTrue(queue.appendWithoutWaiting(Data(repeating: 1, count: 8)))
    XCTAssertFalse(queue.appendWithoutWaiting(Data([2])))
    queue.cancel()
    XCTAssertTrue(queue.fellBehind, "retirement must not erase the overflow that triggered it")
    let evidence = queue.failureState
    XCTAssertEqual(evidence.failure, .readerFellBehind)
    XCTAssertEqual(evidence.bytes, 8)
    XCTAssertEqual(evidence.capacity, 8)
    XCTAssertEqual(evidence.peakBytes, 8)
    XCTAssertEqual(evidence.failedWriteBytes, 1)
    XCTAssertEqual(queue.bufferedBytes, 0)
    XCTAssertGreaterThan(evidence.observedAt, 0)
  }

  func testMinimumReadWaitsAndClampsToCapacityAndMaximum() async {
    let queue = InputBuffer(capacity: 8)
    inputAssertTrue(await queue.append(Data([0, 1])))
    let reading = Task.detached { queue.read(32, minimum: 32) }
    let deadline = ContinuousClock.now + .seconds(2)
    while queue.waitingReaders == 0, ContinuousClock.now < deadline { await Task.yield() }
    XCTAssertEqual(queue.waitingReaders, 1)
    inputAssertTrue(await queue.append(Data([2, 3, 4, 5, 6, 7])))
    inputAssertEqual(await reading.value, .bytes(Data(0..<8), offset: 0))
    inputAssertTrue(await queue.append(Data([8, 9, 10])))
    inputAssertEqual(queue.read(2, minimum: 8), .bytes(Data([8, 9]), offset: 8))
    queue.finish()
    inputAssertEqual(queue.read(32, minimum: 32), .bytes(Data([10]), offset: 10))
    inputAssertEqual(queue.read(32, minimum: 32), .end)
    XCTAssertLessThanOrEqual(queue.peakBytes, 8)
  }

  func testMinimumReadInterruptRetainsPartialBytesAndCancellationUnblocks() async {
    for cancel in [false, true] {
      let queue = InputBuffer(capacity: 8, offset: 100)
      inputAssertTrue(await queue.append(Data([1, 2])))
      let reading = Task.detached { queue.read(8, minimum: 8) }
      let deadline = ContinuousClock.now + .seconds(2)
      while queue.waitingReaders == 0, ContinuousClock.now < deadline { await Task.yield() }
      XCTAssertEqual(queue.waitingReaders, 1)
      if cancel {
        queue.cancel()
        inputAssertEqual(await reading.value, .failure(.cancelled))
      } else {
        queue.interrupt()
        inputAssertEqual(await reading.value, .control)
        queue.finish(.ioError)
        inputAssertEqual(queue.read(8, minimum: 8), .bytes(Data([1, 2]), offset: 100))
        inputAssertEqual(queue.read(8, minimum: 8), .failure(.ioError))
      }
    }
  }

  func testWrappedReadsPreserveBytesAndPhysicalOffsets() async {
    for consumed in 0...8 {
      for appended in 0...consumed {
        let queue = InputBuffer(capacity: 8, offset: 100)
        inputAssertTrue(await queue.append(Data([0, 1, 2, 3, 4, 5, 6, 7])))
        if consumed > 0 {
          inputAssertEqual(
            queue.read(consumed), .bytes(Data((0..<consumed).map(UInt8.init)), offset: 100))
        }
        inputAssertTrue(queue.appendWithoutWaiting(Data((8..<(8 + appended)).map(UInt8.init))))
        queue.finish()
        if consumed < 8 || appended > 0 {
          inputAssertEqual(
            queue.read(16),
            .bytes(
              Data((consumed..<(8 + appended)).map(UInt8.init)), offset: UInt64(100 + consumed)))
        }
        inputAssertEqual(queue.read(1), .end)
        XCTAssertLessThanOrEqual(queue.peakBytes, 8)
      }
    }
  }

  func testFullQueueDiscardsUntilTheReaderHasCaughtUp() {
    let queue = InputBuffer(capacity: 8)
    inputAssertTrue(queue.appendWithoutWaiting(Data([0, 1, 2, 3, 4, 5, 6, 7])))
    inputAssertTrue(queue.appendWithoutWaiting(Data([8, 9, 10, 11])))
    XCTAssertEqual(queue.discardedBytes, 4)
    inputAssertEqual(queue.read(4), .bytes(Data([0, 1, 2, 3]), offset: 0))
    inputAssertTrue(queue.appendWithoutWaiting(Data([12, 13, 14, 15])))
    XCTAssertEqual(queue.discardedBytes, 8, "room alone must not end the hole")
    inputAssertEqual(queue.read(8), .bytes(Data([4, 5, 6, 7]), offset: 4))
    inputAssertTrue(queue.appendWithoutWaiting(Data([16, 17])))
    XCTAssertEqual(queue.discardedBytes, 8)
    inputAssertEqual(queue.read(8), .bytes(Data([16, 17]), offset: 16))
    inputAssertTrue(queue.appendWithoutWaiting(Data(18..<26)))
    inputAssertTrue(queue.appendWithoutWaiting(Data([26, 27, 28])))
    inputAssertEqual(queue.read(8), .bytes(Data(18..<26), offset: 18))
    inputAssertTrue(queue.appendWithoutWaiting(Data([29])))
    inputAssertEqual(queue.read(8), .bytes(Data([29]), offset: 29))
    XCTAssertEqual(queue.discardedBytes, 11)
  }

  func testChunkLargerThanTheQueueStillFails() {
    let queue = InputBuffer(capacity: 2)
    inputAssertFalse(queue.appendWithoutWaiting(Data([0, 1, 2])))
    XCTAssertEqual(queue.failureResource?.kind, .captureQueue)
    inputAssertEqual(queue.read(1), .failure(.noMemory))
    XCTAssertEqual(queue.failureState.failure, .noMemory)
    XCTAssertEqual(queue.failureState.failedWriteBytes, 3)
  }

  func testPlaybackQueueStopsItsReaderWhenItFallsBehind() {
    let queue = InputBuffer(capacity: 4, overflow: .stopReader)
    inputAssertTrue(queue.appendWithoutWaiting(Data([0, 1, 2, 3])))
    inputAssertFalse(queue.appendWithoutWaiting(Data([4])))
    XCTAssertTrue(queue.fellBehind)
    XCTAssertEqual(queue.discardedBytes, 0)
    inputAssertEqual(queue.read(4), .bytes(Data([0, 1, 2, 3]), offset: 0))
    inputAssertEqual(queue.read(1), .failure(.readerFellBehind))
  }

  func testFanoutCountsCaptureDiscardsAfterTheReaderLeaves() {
    let fanout = LiveInputFanout()
    let lagging = UUID()
    _ = fanout.add(lagging, kind: .captureFeed, capacity: 8)
    fanout.publish(Data(repeating: 2, count: 6), offset: 0)
    fanout.publish(Data(repeating: 3, count: 6), offset: 6)
    XCTAssertEqual(fanout.discardedCaptureBytes, 6)
    fanout.remove(lagging, drain: false)
    XCTAssertEqual(fanout.discardedCaptureBytes, 6)
  }

  func testAsyncAppendWrapsAfterPartialRead() async {
    let queue = InputBuffer(capacity: 8)
    inputAssertTrue(await queue.append(Data([0, 1, 2, 3, 4, 5])))
    inputAssertEqual(queue.read(4), .bytes(Data([0, 1, 2, 3]), offset: 0))
    inputAssertTrue(await queue.append(Data([6, 7, 8, 9, 10, 11])))
    inputAssertEqual(queue.read(8), .bytes(Data([4, 5, 6, 7, 8, 9, 10, 11]), offset: 4))
  }

  func testAsyncAppendResumesWithUnreadSourceTail() async {
    let queue = InputBuffer(capacity: 8)
    inputAssertTrue(await queue.append(Data([0, 1, 2, 3, 4, 5])))
    inputAssertEqual(queue.read(4), .bytes(Data([0, 1, 2, 3]), offset: 0))
    let producer = Task { await queue.append(Data([6, 7, 8, 9, 10, 11, 12, 13, 14, 15])) }
    let deadline = ContinuousClock.now + .seconds(2)
    while queue.bufferedBytes < 8, ContinuousClock.now < deadline { await Task.yield() }
    inputAssertEqual(queue.bufferedBytes, 8)
    inputAssertEqual(queue.read(8), .bytes(Data([4, 5, 6, 7, 8, 9, 10, 11]), offset: 4))
    inputAssertTrue(await producer.value)
    inputAssertEqual(queue.read(4), .bytes(Data([12, 13, 14, 15]), offset: 12))
  }

  func testTransportCopiesKeepUpWithBroadcastInput() async {
    let input = InputBuffer(capacity: 65536)
    let playback = InputBuffer(capacity: 262144)
    let capture = InputBuffer(capacity: 262144)
    let packet = Data((0..<4096).map { UInt8($0 % 251) })
    let start = ContinuousClock.now
    for batch in 0..<2048 {
      inputAssertTrue(await input.append(packet))
      guard case .bytes(let received, let offset) = input.read(4096) else {
        return XCTFail("transport lost data")
      }
      inputAssertEqual(offset, UInt64(batch * 4096))
      for subscriber in [playback, capture] {
        inputAssertTrue(subscriber.appendWithoutWaiting(received))
        inputAssertEqual(subscriber.read(4096), .bytes(packet, offset: offset))
      }
    }
    XCTAssertLessThan(
      start.duration(to: .now), .seconds(4),
      "8 MiB through live playback and capture must stay ahead of broadcast arrival")
  }
}
