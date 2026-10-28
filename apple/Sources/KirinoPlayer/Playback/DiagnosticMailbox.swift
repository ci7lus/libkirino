// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation

  final class DiagnosticMailbox<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Value
    init(_ value: Value) { self.value = value }
    func publish(_ value: Value) { lock.withLock { self.value = value } }
    func load() -> Value { lock.withLock { value } }
  }
#endif
