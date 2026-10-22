// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class DVRReceiver: Sendable {
  let lease: LiveInputLease
  let completion: Task<Void, Never>
  init(
    scope: NativeDVRScope, lease: LiveInputLease,
    sealed: @escaping @Sendable () async -> Bool,
    ended: @escaping @Sendable (Bool) async -> Void
  ) {
    self.lease = lease
    completion = Task.detached {
      var stoppedForWindow = false
      while true {
        let read: InputRead = await withCheckedContinuation { continuation in
          DispatchQueue.global().async { continuation.resume(returning: lease.driver.read(4096)) }
        }
        switch read {
        case .bytes(let data, let offset):
          let status = data.withUnsafeBytes {
            kirino_dvr_feed(
              scope.handle, $0.bindMemory(to: UInt8.self).baseAddress, data.count, offset)
          }
          if status != KIRINO_OK {
            await ended(true)
            lease.driver.cancel()
            await lease.driver.join()
            return
          }
          var window = KirinoDVRWindowResult()
          _ = kirino_dvr_window(scope.handle, &window)
          if window.state == KIRINO_DVR_SEALED, !(await sealed()) { stoppedForWindow = true }
        case .control: continue
        case .end:
          await ended(false)
          lease.driver.cancel()
          await lease.driver.join()
          return
        case .failure(let error):
          if error != .cancelled {
            await ended(true)
          }
          lease.driver.cancel()
          await lease.driver.join()
          return
        }
        if stoppedForWindow {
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
