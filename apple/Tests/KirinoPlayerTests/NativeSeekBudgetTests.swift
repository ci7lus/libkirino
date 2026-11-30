// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation
import KirinoAppleBridge
import XCTest

final class NativeSeekBudgetTests: XCTestCase {
  private struct Result {
    var openStatus = KIRINO_OK
    var finalStatus = KIRINO_OK
    var seekBytes: UInt64 = 0
    var prerollBytes: UInt64 = 0
    var audio = false
    var video = false
  }

  private func run(
    target: Int64, budget: UInt64, lookupMilliseconds: UInt32 = 0,
    recoveryMilliseconds: UInt32 = 0, lookupDelay: TimeInterval = 0,
    cancelLookup: Bool = false, postOpenDelay: TimeInterval = 0,
    readMilliseconds: UInt32 = 0, afterReadyDelay: TimeInterval = 0
  ) throws -> Result {
    let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    let input = SeekBudgetSource(
      data: try Data(contentsOf: root.appendingPathComponent(".local/fixtures/group3-images.ts")))
    var source = input.source
    var config = KirinoAppleWorkerConfig()
    config.start_mode = KIRINO_APPLE_START_RECORDING_SEEK
    config.seek_target.kind = KIRINO_APPLE_SEEK_MEDIA_TIME
    config.seek_target.media_time = KirinoTime(
      value: target, timescale: 1000, epoch: 0, valid: true)
    config.seek_preroll_milliseconds = 2000
    config.demux.max_recovery_bytes = budget
    config.demux.max_recovery_milliseconds = recoveryMilliseconds
    config.seek_lookup_milliseconds = lookupMilliseconds
    config.seek_read_milliseconds = readMilliseconds
    if lookupDelay > 0 {
      input.lookupDelay = lookupDelay
      input.cancelLookup = cancelLookup
      config.initialization_context = Unmanaged.passUnretained(input).toOpaque()
      config.initialization_complete = { context in
        let input = Unmanaged<SeekBudgetSource>.fromOpaque(context!).takeUnretainedValue()
        input.armDelay(input.lookupDelay)
        if input.cancelLookup {
          DispatchQueue.global().asyncAfter(deadline: .now() + 0.03) { input.cancel() }
        }
      }
    }
    var worker: OpaquePointer?
    var result = Result()
    result.openStatus = openTestMediaWorker(&source, &config, &worker)
    result.seekBytes = input.seekBytes
    guard let worker else { return result }
    defer { kirino_apple_worker_destroy(worker) }
    let openedBytes = input.totalBytes
    input.armDelay(postOpenDelay)
    var demand = KirinoAppleDemand(audio: true, video: true, position: KirinoTime())
    var delayedAfterReady = false
    for _ in 0..<4096 {
      var view = KirinoAppleStepView()
      result.finalStatus = kirino_apple_worker_step(worker, &demand, &view)
      for offer in [view.audio, view.video] where offer.available {
        var media: OpaquePointer?
        XCTAssertEqual(
          kirino_apple_worker_receive(worker, offer.media.kind, offer.sequence, &media),
          KIRINO_OK)
        if let media {
          defer { kirino_apple_media_release(media) }
          let sample = try XCTUnwrap(kirino_apple_media_sample(media))
          let end = CMTimeAdd(
            CMSampleBufferGetPresentationTimeStamp(sample),
            CMSampleBufferGetDuration(sample))
          XCTAssertGreaterThan(CMTimeGetSeconds(end), Double(target) / 1000)
          if offer.media.kind == KIRINO_MEDIA_AUDIO { result.audio = true }
          if offer.media.kind == KIRINO_MEDIA_VIDEO { result.video = true }
        }
      }
      if result.audio && result.video {
        if afterReadyDelay > 0 && !delayedAfterReady {
          input.armDelay(afterReadyDelay)
          delayedAfterReady = true
        } else if postOpenDelay == 0 && afterReadyDelay == 0 {
          break
        }
      }
      if result.finalStatus != KIRINO_OK && result.finalStatus != KIRINO_AGAIN
        && result.finalStatus != KIRINO_INVALID_DATA
      {
        break
      }
    }
    result.prerollBytes = input.totalBytes - openedBytes
    return result
  }

  func testPrerollReadAllowanceSurvivesDelayBeyondRecoveryAllowance() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024,
      lookupMilliseconds: 1500, recoveryMilliseconds: 50, postOpenDelay: 0.2,
      readMilliseconds: 1500)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertTrue(result.audio)
    XCTAssertTrue(result.video)
    XCTAssertNotEqual(result.finalStatus, KIRINO_LIMIT)
  }

  func testPrerollReadAllowanceEndsWhenSeekOutputIsReady() throws {
    let result = try run(
      target: 1000, budget: 8 * 1024 * 1024,
      lookupMilliseconds: 1500, recoveryMilliseconds: 50,
      readMilliseconds: 1500, afterReadyDelay: 0.2)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertTrue(result.audio)
    XCTAssertTrue(result.video)
    XCTAssertEqual(result.finalStatus, KIRINO_LIMIT)
  }

  func testPrerollReadAllowanceStillExpires() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024,
      recoveryMilliseconds: 1500, postOpenDelay: 0.2, readMilliseconds: 50)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertEqual(result.finalStatus, KIRINO_LIMIT)
  }

  func testLookupAllowanceSurvivesDelayBeyondRecoveryAllowance() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024, lookupMilliseconds: 1500,
      recoveryMilliseconds: 50, lookupDelay: 0.2)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertTrue(result.audio)
    XCTAssertTrue(result.video)
  }

  func testLookupWithoutOverrideRetainsRecoveryDeadline() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024,
      recoveryMilliseconds: 50, lookupDelay: 0.2)
    XCTAssertEqual(result.openStatus, KIRINO_LIMIT)
  }

  func testLookupOverrideStillExpires() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024, lookupMilliseconds: 50,
      recoveryMilliseconds: 1500, lookupDelay: 0.2)
    XCTAssertEqual(result.openStatus, KIRINO_LIMIT)
  }

  func testLookupOverrideStillAllowsCancellation() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024, lookupMilliseconds: 1500,
      recoveryMilliseconds: 50, lookupDelay: 1, cancelLookup: true)
    XCTAssertEqual(result.openStatus, KIRINO_CANCELLED)
  }

  func testLookupAllowanceDoesNotExtendSubsequentPacketReads() throws {
    let result = try run(
      target: 6250, budget: 8 * 1024 * 1024, lookupMilliseconds: 1500,
      recoveryMilliseconds: 50, postOpenDelay: 0.2)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertEqual(result.finalStatus, KIRINO_LIMIT)
  }

  func testSeekAndPrerollEachHaveTheirOwnBoundedReadBudget() throws {
    try checkIndependentReadBudgets(lookupMilliseconds: 0)
  }

  func testSeekAndPrerollEachHaveTheirOwnBoundedReadBudgetWithLookupAllowance() throws {
    try checkIndependentReadBudgets(lookupMilliseconds: 1500)
  }

  private func checkIndependentReadBudgets(lookupMilliseconds: UInt32) throws {
    let target: Int64 = 6250
    var budget: UInt64 = 512 * 1024
    var result = try run(target: target, budget: budget, lookupMilliseconds: lookupMilliseconds)

    // Encoders produce different byte counts. If both reads fit together, pick a
    // limit between the larger read and their sum to expose a shared counter.
    let total = result.seekBytes + result.prerollBytes
    if result.audio && result.video && total <= budget {
      budget = (max(result.seekBytes, result.prerollBytes) + total) / 2
      result = try run(target: target, budget: budget, lookupMilliseconds: lookupMilliseconds)
    }
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertTrue(result.audio)
    XCTAssertTrue(result.video)
    XCTAssertLessThanOrEqual(result.seekBytes, budget)
    XCTAssertLessThanOrEqual(result.prerollBytes, budget)
    XCTAssertGreaterThan(result.seekBytes + result.prerollBytes, budget)
    XCTAssertNotEqual(result.finalStatus, KIRINO_LIMIT)
  }

  func testSeekStillRejectsItsOwnReadBudgetOverrun() throws {
    let budget: UInt64 = 128 * 1024
    let result = try run(target: 6250, budget: budget)
    XCTAssertEqual(result.openStatus, KIRINO_LIMIT)
    XCTAssertLessThanOrEqual(result.seekBytes, budget)
    XCTAssertFalse(result.audio)
    XCTAssertFalse(result.video)
  }

  func testSeekStillRejectsItsOwnReadBudgetOverrunWithLookupAllowance() throws {
    let budget: UInt64 = 128 * 1024
    let result = try run(target: 6250, budget: budget, lookupMilliseconds: 1500)
    XCTAssertEqual(result.openStatus, KIRINO_LIMIT)
    XCTAssertLessThanOrEqual(result.seekBytes, budget)
    XCTAssertFalse(result.audio)
    XCTAssertFalse(result.video)
  }

  func testPrerollStillRejectsItsOwnReadBudgetOverrun() throws {
    let budget: UInt64 = 192 * 1024
    let result = try run(target: 8000, budget: budget)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertLessThan(result.seekBytes, budget)
    XCTAssertEqual(result.finalStatus, KIRINO_LIMIT)
    XCTAssertEqual(result.prerollBytes, budget)
    XCTAssertFalse(result.audio)
    XCTAssertFalse(result.video)
  }

  func testPrerollStillRejectsItsOwnReadBudgetOverrunWithLookupAllowance() throws {
    let budget: UInt64 = 192 * 1024
    let result = try run(target: 8000, budget: budget, lookupMilliseconds: 1500)
    XCTAssertEqual(result.openStatus, KIRINO_OK)
    XCTAssertLessThan(result.seekBytes, budget)
    XCTAssertEqual(result.finalStatus, KIRINO_LIMIT)
    XCTAssertEqual(result.prerollBytes, budget)
    XCTAssertFalse(result.audio)
    XCTAssertFalse(result.video)
  }
}

private final class SeekBudgetSource: @unchecked Sendable {
  private let data: Data
  private var offset = 0
  private var seekStartBytes: UInt64?
  private(set) var totalBytes: UInt64 = 0
  var seekBytes: UInt64 { seekStartBytes.map { totalBytes - $0 } ?? 0 }
  private let lock = NSCondition()
  var lookupDelay: TimeInterval = 0
  var cancelLookup = false
  private var pendingDelay: TimeInterval = 0

  func armDelay(_ delay: TimeInterval) {
    lock.withLock { pendingDelay = delay }
  }

  func cancel() {
    lock.lock()
    cancelled = true
    lock.broadcast()
    lock.unlock()
  }

  private func awaitRead() -> Bool {
    lock.lock()
    defer { lock.unlock() }
    let deadline = Date(timeIntervalSinceNow: pendingDelay)
    pendingDelay = 0
    while !cancelled && Date() < deadline {
      _ = lock.wait(until: deadline)
    }
    return !cancelled
  }
  private var cancelled = false

  init(data: Data) { self.data = data }

  private static func owner(_ context: UnsafeMutableRawPointer?) -> SeekBudgetSource {
    Unmanaged<SeekBudgetSource>.fromOpaque(context!).takeUnretainedValue()
  }

  var source: KirinoSource {
    KirinoSource(
      context: Unmanaged.passUnretained(self).toOpaque(),
      info: { context in
        KirinoSourceInfo(
          finite: true, seekable: true, length_known: true,
          length: UInt64(SeekBudgetSource.owner(context).data.count))
      },
      read: { context, bytes, capacity in
        let input = SeekBudgetSource.owner(context)
        if !input.awaitRead() {
          return KirinoReadResult(status: KIRINO_CANCELLED, count: 0, physical_offset: 0)
        }
        let count = min(capacity, input.data.count - input.offset)
        let start = input.offset
        if count > 0 {
          input.data.copyBytes(to: bytes!, from: start..<(start + count))
          input.offset += count
          input.totalBytes += UInt64(count)
        }
        return KirinoReadResult(
          status: count > 0 ? KIRINO_OK : KIRINO_END, count: count,
          physical_offset: UInt64(start))
      },
      seek: { context, offset, whence in
        let input = SeekBudgetSource.owner(context)
        let base =
          whence == KIRINO_SEEK_SET
          ? 0
          : whence == KIRINO_SEEK_CUR ? input.offset : input.data.count
        let next = Int64(base) + offset
        guard next >= 0, next <= input.data.count else {
          return KirinoSeekResult(status: KIRINO_IO_ERROR, actual_offset: -1)
        }
        if next > 0 && input.seekStartBytes == nil {
          input.seekStartBytes = input.totalBytes
        }
        input.offset = Int(next)
        return KirinoSeekResult(status: KIRINO_OK, actual_offset: next)
      },
      cancel: { context in
        let input = SeekBudgetSource.owner(context)
        input.cancel()
      },
      retain: { context in
        _ = Unmanaged<SeekBudgetSource>.fromOpaque(context!).retain()
      },
      release: { context in
        Unmanaged<SeekBudgetSource>.fromOpaque(context!).release()
      })
  }
}
