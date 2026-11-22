// SPDX-License-Identifier: MPL-2.0
import Foundation

final class LiveInputFanout: @unchecked Sendable {
  private let lock = NSLock()
  private var queues: [UUID: (kind: LiveInputKind, queue: InputBuffer)] = [:]
  private var departedCaptureDiscards = 0
  #if DEBUG
    func diagnosticQueueBytes() -> (playback: Int?, capture: Int?) {
      lock.withLock {
        var playback: Int?
        var capture: Int?
        for entry in queues.values {
          if entry.kind == .livePlayback {
            playback = entry.queue.bufferedBytes
          } else {
            capture = entry.queue.bufferedBytes
          }
        }
        return (playback, capture)
      }
    }
  #endif
  private var tail: UInt64 = 0
  private var ended = false
  private var failure: InputFailure?
  var playbackState: PlaybackInputQueueState? {
    lock.withLock { queues.values.first { $0.kind == .livePlayback }?.queue }?.failureState
  }
  var discardedCaptureBytes: Int {
    lock.withLock { queues.values.reduce(departedCaptureDiscards) { $0 + $1.queue.discardedBytes } }
  }
  #if DEBUG
    func stopLivePlaybackForTesting() {
      lock.withLock {
        queues.values.first { $0.kind == .livePlayback }?.queue.stopReaderForTesting()
      }
    }
  #endif
  func add(
    _ id: UUID, kind: LiveInputKind, capacity: Int, reservation: LiveInputReservation? = nil
  ) -> InputBuffer {
    lock.withLock {
      // Playback paces its reader by the clock, so it can never win back what it lost.
      let queue = InputBuffer(
        capacity: capacity, offset: tail,
        overflow: kind == .livePlayback ? .stopReader : .discard, reservation: reservation)
      queues[id] = (kind, queue)
      if ended { queue.finish(failure) }
      return queue
    }
  }
  func remove(_ id: UUID, drain: Bool) {
    let entry = lock.withLock {
      let entry = queues.removeValue(forKey: id)
      if let entry { departedCaptureDiscards += entry.queue.discardedBytes }
      return entry
    }
    if drain { entry?.queue.finish() } else { entry?.queue.cancel() }
  }
  func publish(_ data: Data, offset: UInt64) {
    let targets = lock.withLock { () -> [InputBuffer] in
      tail = offset + UInt64(data.count)
      return queues.values.map(\.queue)
    }
    for queue in targets { _ = queue.appendWithoutWaiting(data) }
  }
  func finish(_ error: InputFailure? = nil) {
    let targets = lock.withLock {
      ended = true
      failure = error
      return queues.values.map(\.queue)
    }
    for queue in targets { queue.finish(error) }
  }
  var offset: UInt64 { lock.withLock { tail } }
  var bufferedBytes: Int {
    lock.withLock { queues.values.reduce(0) { $0 + $1.queue.bufferedBytes } }
  }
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
  private enum Admission {
    case granted(LiveInputReservation)
    case denied(DVRResourceFailure)
  }
  private func admit(_ bytes: Int, resident: Bool) -> Admission {
    lock.withLock {
      guard bytes >= 0, bytes <= maximum - used else {
        return .denied(
          .init(
            kind: .inputTotal, requested: UInt64(clamping: bytes),
            used: UInt64(used), limit: UInt64(maximum)))
      }
      used += bytes
      peak = max(peak, used)
      let id = UUID()
      probes[id] = { resident ? bytes : 0 }
      return .granted(LiveInputReservation(self, bytes, id))
    }
  }
  func reserve(_ bytes: Int, resident: Bool = true) throws -> LiveInputReservation {
    switch admit(bytes, resident: resident) {
    case .granted(let reservation): return reservation
    case .denied: throw InputFailure.noMemory
    }
  }
  func reserveForDVR(
    _ bytes: Int, resident: Bool = true,
    operation: DVROperation, stage: DVRFailureStage
  ) throws -> LiveInputReservation {
    switch admit(bytes, resident: resident) {
    case .granted(let reservation): return reservation
    case .denied(let resource):
      throw DVRFailure(
        context: .init(
          operation: operation, stage: stage, cause: .input(.noMemory), resource: resource))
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
