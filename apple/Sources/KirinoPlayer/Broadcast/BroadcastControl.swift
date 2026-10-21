// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeBroadcastCollector: @unchecked Sendable {
  let handle: OpaquePointer
  init(retaining handle: OpaquePointer) {
    kirino_broadcast_retain(handle)
    self.handle = handle
  }
  init() throws {
    var value: OpaquePointer?
    try broadcastStatus(kirino_broadcast_create(nil, &value))
    guard let value else { throw BroadcastAccessError.limited }
    handle = value
  }
  deinit { kirino_broadcast_release(handle) }
}
private final class BroadcastPump {
  let timer: DispatchSourceTimer
  init(_ collector: NativeBroadcastCollector) {
    timer = DispatchSource.makeTimerSource(
      queue: DispatchQueue(label: "org.libkirino.broadcast-collector"))
    timer.schedule(deadline: .now(), repeating: .milliseconds(10))
    timer.setEventHandler { _ = kirino_broadcast_process(collector.handle, 0) }
    timer.resume()
  }
  deinit { timer.cancel() }
}
struct BroadcastCommand: Sendable {
  let control: BroadcastControl
  let request: BroadcastRequest
  let token: UInt64
}
final class BroadcastControl: @unchecked Sendable {
  private let lock = NSLock()
  private var collector: NativeBroadcastCollector?
  private var active = false, ready = false
  private var failure: BroadcastAccessError?
  private var token: UInt64 = 0
  private var pump: BroadcastPump?
  init(collector: NativeBroadcastCollector? = nil) { self.collector = collector }
  func begin(_ request: BroadcastRequest) -> BroadcastCommand {
    lock.withLock {
      token &+= 1
      active = !request.information.isEmpty
      ready = false
      pump = nil
      failure = request.valid ? nil : .invalidRequest
      if active && failure == nil && collector == nil {
        do { collector = try NativeBroadcastCollector() } catch {
          failure = error as? BroadcastAccessError ?? .limited
        }
      }
      return BroadcastCommand(control: self, request: request, token: token)
    }
  }
  func native(for command: BroadcastCommand) -> NativeBroadcastCollector? {
    lock.withLock { command.token == token ? collector : nil }
  }
  func publish(_ command: BroadcastCommand, status: KirinoStatus) {
    lock.withLock {
      guard command.token == token else { return }
      if status != KIRINO_OK {
        failure = status == KIRINO_LIMIT ? .limited : .nativeStatus(Int32(status.rawValue))
      }
      ready = failure == nil && active
      if ready, let collector { pump = BroadcastPump(collector) }
    }
  }
  func retire(_ command: BroadcastCommand) {
    lock.withLock {
      if command.token == token {
        active = false
        ready = false
        token &+= 1
        pump = nil
      }
    }
  }
  func disable() {
    lock.withLock {
      active = false
      ready = false
      token &+= 1
      pump = nil
    }
  }
  func current() throws -> (NativeBroadcastCollector, UInt64) {
    try lock.withLock {
      guard active else { throw BroadcastAccessError.disabled }
      if let failure { throw failure }
      guard ready, let collector else { throw BroadcastAccessError.pending }
      return (collector, token)
    }
  }
  func validate(_ receipt: UInt64) throws {
    try lock.withLock {
      guard active else { throw BroadcastAccessError.disabled }
      guard receipt == token, ready else { throw BroadcastAccessError.stale }
    }
  }
}
