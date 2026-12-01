// SPDX-License-Identifier: MPL-2.0
import Foundation

/// What becomes of a reader that falls behind a sender that cannot wait for it.
enum InputOverflowPolicy: Sendable { case discard, stopReader }

final class InputBuffer: @unchecked Sendable {
  private enum State {
    case running, ended
    case failed(InputFailure)
    case cancelled
  }
  private let condition = NSCondition()
  private let capacity: Int
  private var storage: [UInt8]
  private var reservation: LiveInputReservation?
  private var head = 0
  private var count = 0
  private var offset: UInt64
  private var state = State.running
  private var capacityWaiter: CheckedContinuation<Bool, Never>?
  private var peak = 0
  private var lastReadAt: UInt64?
  private var firstFailure: PlaybackInputQueueState?
  var failureState: PlaybackInputQueueState {
    condition.withLock { firstFailure ?? snapshot(failure: nil, write: nil) }
  }
  private func snapshot(failure: InputFailure?, write: Int?) -> PlaybackInputQueueState {
    .init(
      observedAt: DispatchTime.now().uptimeNanoseconds, bytes: count,
      capacity: capacity, peakBytes: peak, position: offset, lastReadAt: lastReadAt,
      failure: failure, failedWriteBytes: write)
  }
  private func rememberFailure(_ failure: InputFailure, write: Int? = nil) {
    if firstFailure == nil { firstFailure = snapshot(failure: failure, write: write) }
  }
  private var readers = 0
  private var controlPending = false
  // Mirror read's admission threshold without retaining the buffer lock.
  func isReadUnsatisfied(maximum: Int, minimum: Int) -> Bool {
    condition.withLock {
      guard case .running = state else { return false }
      let required = min(maximum, minimum, storage.count)
      return required > 0 && count < required && !controlPending
    }
  }
  var waitingReaders: Int { condition.withLock { readers } }
  var peakBytes: Int { condition.withLock { peak } }
  var position: UInt64 { condition.withLock { offset } }

  #if DEBUG
    func diagnosticSnapshot() -> InputDiagnosticSnapshot {
      condition.withLock {
        var value = InputDiagnosticSnapshot(observedAt: diagnosticUptime(), sourceKind: "buffer")
        switch state {
        case .running: value.phase = "running"
        case .ended: value.phase = "ended"
        case .failed: value.phase = "failed"
        case .cancelled: value.phase = "cancelled"
        }
        value.bufferedBytes = count
        value.capacityBytes = capacity
        value.waitingReaders = readers
        return value
      }
    }
  #endif

  private let overflow: InputOverflowPolicy
  init(
    capacity: Int, offset: UInt64 = 0, overflow: InputOverflowPolicy = .discard,
    reservation: LiveInputReservation? = nil
  ) {
    precondition(capacity > 0)
    self.capacity = capacity
    self.overflow = overflow
    self.reservation = reservation
    storage = [UInt8](repeating: 0, count: capacity)
    self.offset = offset
  }

  // Async producers suspend here rather than blocking their executor.
  func append(_ data: Data) async -> Bool {
    var consumed = 0
    while consumed < data.count {
      guard await waitForSpace() else { return false }
      let written = condition.withLock { () -> Int in
        guard case .running = state else { return 0 }
        let size = min(data.count - consumed, storage.count - count)
        copyIn(data, offset: consumed, length: size)
        count += size
        peak = max(peak, count)
        condition.broadcast()
        return size
      }
      guard written > 0 else { return false }
      consumed += written
    }
    return true
  }

  #if DEBUG
    // Set before production begins; invoked without the buffer lock.
    var afterPartialAppendForTesting: (@Sendable (Int, Int) -> Void)?
  #endif

  // URLSession's dedicated serial delegate queue may block under backpressure.
  func appendBlocking(_ data: Data) -> Bool {
    condition.lock()
    defer { condition.unlock() }
    var consumed = 0
    while consumed < data.count {
      while count == storage.count {
        guard case .running = state else { return false }
        condition.wait()
      }
      guard case .running = state else { return false }
      let size = min(data.count - consumed, storage.count - count)
      copyIn(data, offset: consumed, length: size)
      consumed += size
      count += size
      peak = max(peak, count)
      condition.broadcast()
      #if DEBUG
        if consumed < data.count, let hook = afterPartialAppendForTesting {
          condition.unlock()
          hook(consumed, data.count)
          condition.lock()
          guard case .running = state else { return false }
        }
      #endif
    }
    return true
  }

  private var admissionFailure: DVRResourceFailure?
  private var discarded = 0
  private var gapBytes = 0
  var failureResource: DVRResourceFailure? { condition.withLock { admissionFailure } }

  var bufferedBytes: Int { condition.withLock { count } }
  var discardedBytes: Int { condition.withLock { discarded } }
  var fellBehind: Bool {
    condition.withLock {
      if firstFailure?.failure == .readerFellBehind { return true }
      if case .failed(.readerFellBehind) = state { return true }
      return false
    }
  }
  #if DEBUG
    func stopReaderForTesting() {
      condition.withLock {
        rememberFailure(.readerFellBehind)
        state = .failed(.readerFellBehind)
        condition.broadcast()
      }
    }
  #endif

  /// A reader that has fallen behind loses what arrives until it has caught up, so one
  /// stall leaves one hole in its contiguous bytes instead of many small ones.
  func appendWithoutWaiting(_ data: Data) -> Bool {
    condition.withLock {
      guard case .running = state else { return false }
      guard data.count <= storage.count else {
        admissionFailure = .init(
          kind: .captureQueue, requested: UInt64(data.count),
          used: UInt64(count), limit: UInt64(storage.count))
        state = .failed(.noMemory)
        rememberFailure(.noMemory, write: data.count)
        condition.broadcast()
        return false
      }
      guard gapBytes == 0 || count == 0, data.count <= storage.count - count else {
        if overflow == .stopReader {
          rememberFailure(.readerFellBehind, write: data.count)
          state = .failed(.readerFellBehind)
          condition.broadcast()
          return false
        }
        gapBytes += data.count
        discarded += data.count
        return true
      }
      offset += UInt64(gapBytes)
      gapBytes = 0
      copyIn(data, offset: 0, length: data.count)
      count += data.count
      peak = max(peak, count)
      condition.broadcast()
      return true
    }
  }

  private func copyIn(_ data: Data, offset: Int, length: Int) {
    guard length > 0 else { return }
    let tail = (head + count) % storage.count
    let first = min(length, storage.count - tail)
    data.withUnsafeBytes { source in
      storage.withUnsafeMutableBytes { destination in
        destination.baseAddress!.advanced(by: tail).copyMemory(
          from: source.baseAddress!.advanced(by: offset), byteCount: first)
        if first < length {
          destination.baseAddress!.copyMemory(
            from: source.baseAddress!.advanced(by: offset + first),
            byteCount: length - first)
        }
      }
    }
  }

  func waitForSpace() async -> Bool {
    await withCheckedContinuation { continuation in
      condition.lock()
      guard case .running = state else {
        condition.unlock()
        continuation.resume(returning: false)
        return
      }
      if count < storage.count {
        condition.unlock()
        continuation.resume(returning: true)
      } else {
        precondition(capacityWaiter == nil)
        capacityWaiter = continuation
        condition.unlock()
      }
    }
  }

  /// `whileWaiting` runs on the reading thread every few milliseconds while no data is
  /// available, without the buffer's lock.
  func read(
    _ maximum: Int, minimum: Int = 1, whileWaiting: (() -> Void)? = nil
  ) -> InputRead {
    guard maximum > 0, minimum > 0 else { return .failure(.invalidRequest) }
    condition.lock()
    let required = min(maximum, minimum, storage.count)
    while true {
      if controlPending {
        controlPending = false
        condition.unlock()
        return .control
      }
      if count > 0 {
        guard case .running = state else { break }
        if count >= required { break }
      }
      switch state {
      case .running:
        readers += 1
        if let whileWaiting {
          let signalled = condition.wait(until: Date(timeIntervalSinceNow: 0.004))
          readers -= 1
          if !signalled {
            condition.unlock()
            whileWaiting()
            condition.lock()
          }
        } else {
          condition.wait()
          readers -= 1
        }
      case .ended:
        condition.unlock()
        return .end
      case .failed(let error):
        condition.unlock()
        return .failure(error)
      case .cancelled:
        condition.unlock()
        return .failure(.cancelled)
      }
    }
    let size = min(maximum, count)
    let first = min(size, storage.count - head)
    let startIndex = head
    var bytes = Data(count: size)
    storage.withUnsafeBytes { source in
      bytes.withUnsafeMutableBytes { destination in
        destination.baseAddress!.copyMemory(
          from: source.baseAddress!.advanced(by: startIndex), byteCount: first)
        if first < size {
          destination.baseAddress!.advanced(by: first).copyMemory(
            from: source.baseAddress!, byteCount: size - first)
        }
      }
    }
    let start = offset
    offset += UInt64(size)
    head = (head + size) % storage.count
    count -= size
    lastReadAt = DispatchTime.now().uptimeNanoseconds
    condition.broadcast()
    let waiter = capacityWaiter
    capacityWaiter = nil
    condition.unlock()
    waiter?.resume(returning: true)
    return .bytes(bytes, offset: start)
  }

  func finish(_ error: InputFailure? = nil) {
    condition.lock()
    if case .running = state {
      if let error { rememberFailure(error) }
      state = error.map(State.failed) ?? .ended
    }
    let waiter = capacityWaiter
    capacityWaiter = nil
    condition.broadcast()
    condition.unlock()
    waiter?.resume(returning: false)
  }

  func interrupt() {
    condition.withLock {
      controlPending = true
      condition.broadcast()
    }
  }

  func cancel() {
    condition.lock()
    state = .cancelled
    count = 0
    storage = []
    reservation = nil
    let waiter = capacityWaiter
    capacityWaiter = nil
    condition.broadcast()
    condition.unlock()
    waiter?.resume(returning: false)
  }
}
