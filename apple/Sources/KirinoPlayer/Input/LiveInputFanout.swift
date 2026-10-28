// SPDX-License-Identifier: MPL-2.0
import Foundation

final class LiveInputFanout: @unchecked Sendable {
  private let lock = NSLock()
  private var queues: [UUID: InputBuffer] = [:]
  #if DEBUG
    private var diagnosticKinds: [UUID: LiveInputKind] = [:]
    func setDiagnosticKind(_ id: UUID, kind: LiveInputKind) {
      lock.withLock { diagnosticKinds[id] = kind }
    }
    func diagnosticQueueBytes() -> (playback: Int?, capture: Int?) {
      lock.withLock {
        var playback: Int?
        var capture: Int?
        for (id, kind) in diagnosticKinds {
          guard let queue = queues[id] else { continue }
          if kind == .livePlayback {
            playback = queue.bufferedBytes
          } else {
            capture = queue.bufferedBytes
          }
        }
        return (playback, capture)
      }
    }
  #endif
  private var tail: UInt64 = 0
  private var ended = false
  private var failure: InputFailure?
  func add(_ id: UUID, capacity: Int) -> InputBuffer {
    lock.withLock {
      let queue = InputBuffer(capacity: capacity, offset: tail)
      queues[id] = queue
      if ended { queue.finish(failure) }
      return queue
    }
  }
  func remove(_ id: UUID, drain: Bool) {
    let queue = lock.withLock {
      #if DEBUG
        diagnosticKinds.removeValue(forKey: id)
      #endif
      return queues.removeValue(forKey: id)
    }
    if drain { queue?.finish() } else { queue?.cancel() }
  }
  func publish(_ data: Data, offset: UInt64) {
    let targets = lock.withLock { () -> [InputBuffer] in
      tail = offset + UInt64(data.count)
      return Array(queues.values)
    }
    for queue in targets { _ = queue.appendWithoutWaiting(data) }
  }
  func finish(_ error: InputFailure? = nil) {
    let targets = lock.withLock {
      ended = true
      failure = error
      return Array(queues.values)
    }
    for queue in targets { queue.finish(error) }
  }
  var offset: UInt64 { lock.withLock { tail } }
  var bufferedBytes: Int { lock.withLock { queues.values.reduce(0) { $0 + $1.bufferedBytes } } }
}

final class LiveInputBudget: @unchecked Sendable {
  #if DEBUG
    func diagnosticReservations() -> (used: Int, peak: Int) {
      lock.withLock { (used, peak) }
    }
  #endif
  private let lock = NSLock()
  let maximum: Int
  private var used = 0
  private var peak = 0
  private var probes: [UUID: @Sendable () -> Int] = [:]
  init(_ maximum: Int) { self.maximum = maximum }
  func reserve(_ bytes: Int, resident: Bool = true) throws -> LiveInputReservation {
    try lock.withLock {
      guard bytes >= 0, bytes <= maximum - used else { throw InputFailure.noMemory }
      used += bytes
      peak = max(peak, used)
      let id = UUID()
      probes[id] = { resident ? bytes : 0 }
      return LiveInputReservation(self, bytes, id)
    }
  }
  func setProbe(_ id: UUID, _ probe: @escaping @Sendable () -> Int) {
    lock.withLock { probes[id] = probe }
  }
  func release(_ bytes: Int, id: UUID) {
    let old = lock.withLock { () -> (@Sendable () -> Int)? in
      used -= bytes
      return probes.removeValue(forKey: id)
    }
    withExtendedLifetime(old) {}
  }
  var statistics: (used: Int, peak: Int, resident: Int) {
    let state = lock.withLock { (used, peak, Array(probes.values)) }
    return (state.0, state.1, state.2.reduce(0) { $0 + $1() })
  }
}
final class LiveInputReservation: @unchecked Sendable {
  private let owner: LiveInputBudget
  private let id: UUID
  let bytes: Int
  init(_ owner: LiveInputBudget, _ bytes: Int, _ id: UUID) {
    self.owner = owner
    self.bytes = bytes
    self.id = id
  }
  func setResidentProbe(_ probe: @escaping @Sendable () -> Int) { owner.setProbe(id, probe) }
  deinit { owner.release(bytes, id: id) }
}
