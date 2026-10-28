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
    let scopeID = scope.statusValue().dvr_id
    completion = Task.detached {
      func end(_ cause: DVRReceiveEnd.Cause) -> DVRReceiveEnd {
        .init(
          scopeID: scopeID, receiverGeneration: generation, receptionID: lease.receptionID,
          connectionRevision: lease.connectionRevision, cause: cause)
      }
      while true {
        let read: InputRead = await withCheckedContinuation { continuation in
          DispatchQueue.global().async { continuation.resume(returning: lease.driver.read(4096)) }
        }
        switch read {
        case .bytes(let data, let offset):
          var detail = KirinoDVRFailureDetail()
          let result = data.withUnsafeBytes {
            kirino_dvr_feed(
              scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, offset, &detail)
          }
          if result != KIRINO_OK {
            await ended(end(.nativeFeed(.init(detail))))
            lease.driver.cancel()
            await lease.driver.join()
            return
          }
          let state = scope.statusValue()
          if state.window.state == KIRINO_DVR_SEALED {
            if !(await sealed(end(.windowSealed(DVRHistoryEnd(state.last_history_end))))) {
              lease.driver.cancel()
              await lease.driver.join()
              return
            }
          }
        case .control: continue
        case .end:
          await ended(end(.inputEnded))
          lease.driver.cancel()
          await lease.driver.join()
          return
        case .failure(let error):
          let cause: DVRReceiveEnd.Cause =
            error == .cancelled
            ? .cancelled : .inputFailure(.init(error), lease.driver.failureResource)
          await ended(end(cause))
          lease.driver.cancel()
          await lease.driver.join()
          return
        }
      }
    }
  }
  func cancel() { lease.driver.cancel() }
  func join() async { await completion.value }
}
