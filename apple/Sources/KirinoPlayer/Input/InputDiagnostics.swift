// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation

  typealias InputDiagnosticSnapshot = PlaybackVideoInputSnapshot
  typealias WorkerDiagnosticSnapshot = PlaybackVideoWorkerSnapshot

  func diagnosticUptime() -> UInt64 { DispatchTime.now().uptimeNanoseconds }

  final class InputDiagnosticPublisher: @unchecked Sendable {
    private let lock = NSLock()
    private var value = InputDiagnosticSnapshot(observedAt: 0, sourceKind: "httpLive")
    func activate(revision: UInt64) {
      lock.withLock {
        value = .init(observedAt: diagnosticUptime(), sourceKind: "httpLive")
        value.connectionRevision = revision
        value.phase = "opening"
      }
    }
    @discardableResult func publish(_ next: InputDiagnosticSnapshot, revision: UInt64) -> Bool {
      lock.withLock {
        guard value.connectionRevision == revision else { return false }
        value = next
        return true
      }
    }
    func load() -> InputDiagnosticSnapshot { lock.withLock { value } }
  }
#endif
