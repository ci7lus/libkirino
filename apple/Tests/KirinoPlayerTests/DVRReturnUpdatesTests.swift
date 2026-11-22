// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

final class DVRReturnUpdatesTests: XCTestCase, @unchecked Sendable {
  func testProgressDeliveryCanCancelAnotherSubscriber() async throws {
    let updates = DVRReturnUpdates()
    let cancelledStream = updates.stream()
    let activeStream = updates.stream()
    let executor = DVRReturnManualExecutor()
    let cancelled = Task(executorPreference: executor) {
      for await _ in cancelledStream {}
    }
    let active = Task(executorPreference: executor) {
      var iterator = activeStream.makeAsyncIterator()
      return await iterator.next()?.operationID
    }
    executor.runNext()
    executor.runNext()
    executor.onNextEnqueue { cancelled.cancel() }

    let progress = progress()
    updates.publish(progress)
    executor.runPending()
    await cancelled.value
    inputAssertEqual(await active.value, progress.operationID)

    let replay = updates.stream()
    var iterator = replay.makeAsyncIterator()
    inputAssertEqual(await iterator.next()?.operationID, progress.operationID)
  }

  func testLatestReplayBufferAndSubscriberLimitSurviveCancellation() async {
    let updates = DVRReturnUpdates()
    let first = progress()
    let latest = progress()
    updates.publish(first)
    let streams = (0..<8).map { _ in updates.stream() }
    var rejected = updates.stream().makeAsyncIterator()
    inputAssertTrue(await rejected.next() == nil)
    updates.publish(latest)
    for stream in streams {
      var iterator = stream.makeAsyncIterator()
      inputAssertEqual(await iterator.next()?.operationID, latest.operationID)
    }

    let executor = DVRReturnManualExecutor()
    let cancelled = Task(executorPreference: executor) {
      for await _ in streams[0] {}
    }
    executor.runNext()
    cancelled.cancel()
    executor.runPending()
    await cancelled.value

    var replacement = updates.stream().makeAsyncIterator()
    inputAssertEqual(await replacement.next()?.operationID, latest.operationID)
    let completed = progress()
    updates.publish(completed)
    inputAssertEqual(await replacement.next()?.operationID, completed.operationID)
    var survivor = streams[1].makeAsyncIterator()
    inputAssertEqual(await survivor.next()?.operationID, completed.operationID)
  }

  private func progress() -> DVRReturnProgress {
    DVRReturnProgress(
      operationID: UUID(), mode: .preserveDelay, phase: .completed,
      requested: nil, current: nil, edge: nil, sourceGap: nil, effectiveRate: 1, failure: nil)
  }
}

private final class DVRReturnManualExecutor: TaskExecutor, @unchecked Sendable {
  private let lock = NSLock()
  private var jobs: [UnownedJob] = []
  private var nextEnqueue: (@Sendable () -> Void)?
  func onNextEnqueue(_ body: @escaping @Sendable () -> Void) {
    lock.withLock { nextEnqueue = body }
  }
  func enqueue(_ job: consuming ExecutorJob) {
    let unowned = UnownedJob(job)
    let callback = lock.withLock {
      jobs.append(unowned)
      let callback = nextEnqueue
      nextEnqueue = nil
      return callback
    }
    callback?()
  }
  func runNext() {
    let job = lock.withLock { jobs.removeFirst() }
    job.runSynchronously(on: asUnownedTaskExecutor())
  }
  func runPending() {
    while lock.withLock({ !jobs.isEmpty }) { runNext() }
  }
}
