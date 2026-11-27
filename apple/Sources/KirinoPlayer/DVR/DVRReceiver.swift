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
      var reportedSealRevision: UInt64?
      while true {
        let cause: DVRReceiveEnd.Cause = await withCheckedContinuation { continuation in
          DispatchQueue.global().async { [reportedSealRevision] in
            continuation.resume(
              returning: Self.receive(scope: scope, lease: lease, afterSeal: reportedSealRevision))
          }
        }
        let event = DVRReceiveEnd(
          scopeID: scope.statusValue().dvr_id, receiverGeneration: generation,
          receptionID: lease.receptionID, connectionRevision: lease.connectionRevision, cause: cause
        )
        if case .windowSealed(let end) = cause {
          if await sealed(event) {
            reportedSealRevision = end?.revision
            continue
          }
        } else {
          await ended(event)
        }
        lease.driver.cancel()
        await lease.driver.join()
        return
      }
    }
  }

  private static func receive(
    scope: NativeDVRScope, lease: LiveInputLease, afterSeal revision: UInt64?
  ) -> DVRReceiveEnd.Cause {
    while true {
      switch lease.driver.read(4096) {
      case .bytes(let data, let offset):
        var detail = KirinoDVRFailureDetail()
        let result = data.withUnsafeBytes {
          kirino_dvr_feed(
            scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, offset, &detail)
        }
        guard result == KIRINO_OK else { return .nativeFeed(.init(detail)) }
        var end = KirinoDVRHistoryEnd()
        if kirino_dvr_sealed_history_end(scope.handle, &end), end.event_revision != revision {
          return .windowSealed(DVRHistoryEnd(end))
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
