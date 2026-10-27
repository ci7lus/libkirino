// SPDX-License-Identifier: MPL-2.0
import Foundation

/// Session-owned revocation is synchronous; delivery to AVKit remains on MainActor.
final class PictureInPictureBindingGate: @unchecked Sendable {
  enum Event: Sendable { case changed, ended, invalidated }
  private let lock = NSLock()
  private var valid = true
  private let notify: @Sendable (Event) -> Void
  init(notify: @escaping @Sendable (Event) -> Void) { self.notify = notify }
  var isValid: Bool { lock.withLock { valid } }
  func signal() { if isValid { notify(.changed) } }
  func invalidate(_ event: Event) {
    let changed = lock.withLock {
      let old = valid
      valid = false
      return old
    }
    if changed { notify(event) }
  }
}
