// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class DVRReceiver: Sendable {
  let lease: LiveInputLease
  let completion: Task<Void, Never>
  init(
    scope: NativeDVRScope, lease: LiveInputLease, generation: UInt64,
    sealed: @escaping @Sendable (DVRReceiveEnd) async -> Bool,
    ended: @escaping @Sendable (DVRReceiveEnd) async -> Void
  ) {
    self.lease = lease
    completion = Task.detached {
      while true {
        let cause: DVRReceiveEnd.Cause = await withCheckedContinuation { continuation in
          DispatchQueue.global().async {
            continuation.resume(returning: Self.receive(scope: scope, lease: lease))
          }
        }
        let event = DVRReceiveEnd(
          scopeID: scope.statusValue().dvr_id, receiverGeneration: generation,
          receptionID: lease.receptionID, connectionRevision: lease.connectionRevision, cause: cause
        )
        if case .windowSealed = cause {
          if await sealed(event) { continue }
        } else {
          await ended(event)
        }
        lease.driver.cancel()
        await lease.driver.join()
        return
      }
    }
  }

  private static func receive(scope: NativeDVRScope, lease: LiveInputLease) -> DVRReceiveEnd.Cause {
    while true {
      switch lease.driver.read(4096) {
      case .bytes(let data, let offset):
        var detail = KirinoDVRFailureDetail()
        let result = data.withUnsafeBytes {
          kirino_dvr_feed(
            scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, offset, &detail)
        }
        guard result == KIRINO_OK else { return .nativeFeed(.init(detail)) }
        let state = scope.statusValue()
        if state.window.state == KIRINO_DVR_SEALED {
          return .windowSealed(DVRHistoryEnd(state.last_history_end))
        }
      case .control: continue
      case .end: return .inputEnded
      case .failure(let error):
        return error == .cancelled
          ? .cancelled : .inputFailure(.init(error), lease.driver.failureResource)
      }
    }
  }
  func cancel() { lease.driver.cancel() }
  func join() async { await completion.value }
}
