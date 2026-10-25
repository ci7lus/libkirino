// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class HTTPRecordingBootstrap: @unchecked Sendable {
  typealias TailFactory = @Sendable (UInt64, UInt64) -> HTTPInput
  private weak var input: HTTPInput?
  private let state = NSLock()
  private let consumption = NSLock()
  private let headLimit: Int
  private let initializationLimit: Int
  private var prefixStart: UInt64?
  private var seededInitialization: Bool
  private var head = Data()
  private var primaryCursor: UInt64
  private var transportCursor: UInt64
  private var cancelled = false
  private var initializing = true
  private var probing = false
  private var probeIssued = false
  private weak var probe: HTTPRecordingProbeInput?
  let capabilities: InputCapabilities
  let witness: InputWitness
  private let tailFactory: TailFactory?
  let pacer = RecordingProbePacer()

  init(
    input: HTTPInput, initialOffset: UInt64? = 0,
    maximumInitializationBytes: Int = 16 * 1024 * 1024 + 256 * 1024,
    initializationPrefix: Data? = nil,
    tailFactory: TailFactory? = nil
  ) throws {
    let capabilities = input.capabilities
    guard capabilities.finite, capabilities.seekable, let length = capabilities.length,
      length > 0, length <= UInt64(Int64.max), maximumInitializationBytes > 0,
      initialOffset.map({ $0 <= length }) ?? true,
      initializationPrefix.map({
        !$0.isEmpty && $0.count <= maximumInitializationBytes
          && UInt64($0.count) <= length && initialOffset == 0
          && input.identityWitness.evidence.confidence == .verified
      }) ?? true
    else { throw InputFailure.unsupported }
    self.input = input
    self.capabilities = capabilities
    witness = input.identityWitness
    initializationLimit = maximumInitializationBytes
    prefixStart = initialOffset
    seededInitialization = initializationPrefix != nil
    head = initializationPrefix ?? Data()
    primaryCursor = initialOffset ?? 0
    transportCursor = initializationPrefix.map { UInt64($0.count) } ?? initialOffset ?? 0
    headLimit = Int(min(length, UInt64(KIRINO_RECORDING_ENDPOINT_BYTES)))
    self.tailFactory = tailFactory
  }

  func makeProbe() throws -> any InputDriver {
    try state.withLock {
      guard !cancelled, !probeIssued, prefixStart == 0, let tailFactory
      else { throw InputFailure.unsupported }
      let value = HTTPRecordingProbeInput(bootstrap: self, tailFactory: tailFactory)
      probe = value
      probeIssued = true
      probing = true
      return value
    }
  }

  @discardableResult func finishInitialization() -> Data? {
    state.withLock {
      guard initializing else { return nil }
      let retained = prefixStart == 0 && witness.evidence.confidence == .verified ? head : nil
      initializing = false
      if seededInitialization {
        seededInitialization = false
        head.removeAll()
        prefixStart = nil
        transportCursor = primaryCursor
      }
      discardFinishedHead()
      return retained
    }
  }

  func readPlayback(_ maximum: Int) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    consumption.lock()
    defer { consumption.unlock() }
    if let result = state.withLock({ () -> InputRead? in
      guard !cancelled else { return .failure(.cancelled) }
      guard let prefixStart else { return .failure(.invalidRequest) }
      if primaryCursor < transportCursor, primaryCursor >= prefixStart,
        primaryCursor - prefixStart < UInt64(head.count)
      {
        let index = Int(primaryCursor - prefixStart)
        let count = min(maximum, head.count - index)
        let offset = primaryCursor
        let bytes = head.subdata(in: index..<(index + count))
        primaryCursor += UInt64(count)
        discardFinishedHead()
        return .bytes(bytes, offset: offset)
      }
      return nil
    }) {
      return result
    }
    guard let input else { return .failure(.cancelled) }
    if state.withLock({ seededInitialization }) {
      let target = state.withLock { primaryCursor }
      let result = input.rawSeek(Int64(target), whence: KIRINO_SEEK_SET)
      guard result.status == KIRINO_OK else { return .failure(.ioError) }
      state.withLock { seededInitialization = false }
    }
    let allowance = state.withLock {
      probing && prefixStart == 0 && transportCursor < UInt64(headLimit)
        ? min(maximum, headLimit - Int(transportCursor)) : 0
    }
    let reserved = allowance > 0 ? pacer.acquire(allowance) : 0
    if allowance > 0, reserved == 0, state.withLock({ cancelled }) { return .failure(.cancelled) }
    let result = input.rawRead(reserved > 0 ? reserved : maximum)
    if reserved > 0 { pacer.refund(reserved - result.byteCount) }
    return state.withLock {
      guard !cancelled else { return .failure(.cancelled) }
      if case .bytes(let bytes, let offset) = result {
        retainHead(bytes, offset: offset)
        transportCursor = offset + UInt64(bytes.count)
        primaryCursor = transportCursor
        discardFinishedHead()
      }
      return result
    }
  }

  func readHead(at cursor: UInt64, maximum: Int) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    consumption.lock()
    defer { consumption.unlock() }
    guard cursor < UInt64(headLimit) else { return .end }
    let wanted = min(maximum, headLimit - Int(cursor))
    while true {
      let snapshot = state.withLock { (cancelled || !probing, head.count, transportCursor) }
      guard !snapshot.0 else { return .failure(.cancelled) }
      if snapshot.1 >= Int(cursor) + wanted {
        return state.withLock {
          .bytes(head.subdata(in: Int(cursor)..<(Int(cursor) + wanted)), offset: cursor)
        }
      }
      guard snapshot.2 == UInt64(snapshot.1), let input else {
        return .failure(.ioError)
      }
      let reserved = pacer.acquire(Int(cursor) + wanted - snapshot.1)
      guard reserved > 0 else { return .failure(.cancelled) }
      let result = input.rawRead(reserved, coalescing: true)
      pacer.refund(reserved - result.byteCount)
      let terminal = state.withLock { () -> InputRead? in
        // A cancellation may race a successful read. Keep these bytes for playback.
        if case .bytes(let bytes, let offset) = result {
          guard offset == UInt64(head.count), head.count + bytes.count <= headLimit else {
            return .failure(.ioError)
          }
          head.append(bytes)
          transportCursor = offset + UInt64(bytes.count)
        }
        guard !cancelled, probing else { return .failure(.cancelled) }
        switch result {
        case .bytes: return nil
        case .control: return .control
        case .end, .failure:
          if cursor < UInt64(head.count) {
            return .bytes(head.subdata(in: Int(cursor)..<head.count), offset: cursor)
          }
          return result
        }
      }
      if let terminal { return terminal }
    }
  }

  func seekPlayback(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    consumption.lock()
    defer { consumption.unlock() }
    if state.withLock({ cancelled }) { return .init(status: KIRINO_CANCELLED, actual_offset: -1) }
    let target = state.withLock { () -> UInt64? in
      guard let length = capabilities.length else { return nil }
      return inputSeekPosition(offset, whence: whence, cursor: primaryCursor, length: length)
    }
    guard let target else { return .init(status: KIRINO_INVALID_DATA, actual_offset: -1) }
    let local = state.withLock { () -> Bool in
      guard let prefixStart else { return false }
      if target == primaryCursor { return true }
      guard target >= prefixStart, target <= transportCursor,
        transportCursor - prefixStart <= UInt64(head.count)
      else { return false }
      primaryCursor = target
      return true
    }
    if local { return .init(status: KIRINO_OK, actual_offset: Int64(target)) }
    let currentProbe = state.withLock { probe }
    currentProbe?.invalidate()
    guard let input else { return .init(status: KIRINO_CANCELLED, actual_offset: -1) }
    let result = input.rawSeek(Int64(target), whence: KIRINO_SEEK_SET)
    if result.status == KIRINO_OK {
      state.withLock {
        head.removeAll()
        prefixStart = target
        primaryCursor = target
        transportCursor = target
        probing = false
      }
    }
    return result
  }

  func cancelPlayback() {
    let currentProbe = state.withLock {
      cancelled = true
      return probe
    }
    pacer.cancel()
    currentProbe?.cancel()
  }

  func cancelProbe() {
    state.withLock { probing = false }
    pacer.cancel()
    input?.rawInterrupt()
  }

  func interrupt() { input?.rawInterrupt() }

  private func retainHead(_ bytes: Data, offset: UInt64) {
    guard initializing || probing, let prefixStart,
      offset == prefixStart + UInt64(head.count), head.count < initializationLimit
    else { return }
    head.append(bytes.prefix(initializationLimit - head.count))
  }

  private func discardFinishedHead() {
    if !initializing, !probing, primaryCursor >= transportCursor { head.removeAll() }
  }
}

private final class HTTPRecordingProbeInput: InputDriver, @unchecked Sendable {
  private let bootstrap: HTTPRecordingBootstrap
  private let tailFactory: HTTPRecordingBootstrap.TailFactory
  private let state = NSLock()
  private let reading = NSLock()
  private var cursor: UInt64 = 0
  private var failure: InputFailure?
  private var tail: RecordingProbeTail?
  var capabilities: InputCapabilities { bootstrap.capabilities }
  var identityWitness: InputWitness { bootstrap.witness }

  init(bootstrap: HTTPRecordingBootstrap, tailFactory: @escaping HTTPRecordingBootstrap.TailFactory)
  {
    self.bootstrap = bootstrap
    self.tailFactory = tailFactory
  }

  func open() async throws -> InputCapabilities {
    if let failure = state.withLock({ failure }) { throw failure }
    return capabilities
  }

  func read(_ maximum: Int) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    reading.lock()
    defer { reading.unlock() }
    let snapshot = state.withLock { (failure, cursor, tail) }
    if let failure = snapshot.0 { return .failure(failure) }
    let result: InputRead
    if let tail = snapshot.2, snapshot.1 >= tail.start {
      result = tail.read(at: snapshot.1, maximum: maximum)
    } else {
      result = bootstrap.readHead(at: snapshot.1, maximum: maximum)
    }
    return state.withLock {
      if let failure { return .failure(failure) }
      if case .bytes(let bytes, let offset) = result {
        cursor = offset + UInt64(bytes.count)
      }
      return result
    }
  }

  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    state.withLock {
      if let failure { return .init(status: failure.status, actual_offset: -1) }
      guard let length = capabilities.length,
        let target = inputSeekPosition(offset, whence: whence, cursor: cursor, length: length)
      else { return .init(status: KIRINO_INVALID_DATA, actual_offset: -1) }
      // Only the native endpoint transition uses negative END-relative
      // positioning. Demux header rewinds use SET, including overlap at zero.
      if whence == KIRINO_SEEK_END, offset < 0 {
        guard tail == nil, length - target <= UInt64(KIRINO_RECORDING_ENDPOINT_BYTES)
        else { return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1) }
        tail = RecordingProbeTail(
          input: tailFactory(target, length - 1), start: target,
          end: length, pacer: bootstrap.pacer)
      } else if let tail {
        guard target >= tail.start else {
          return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1)
        }
      } else {
        guard target < min(length, UInt64(KIRINO_RECORDING_ENDPOINT_BYTES)) || target == length
        else { return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1) }
      }
      cursor = target
      return .init(status: KIRINO_OK, actual_offset: Int64(target))
    }
  }

  func invalidate() { finish(.unsupported) }
  func cancel() { finish(.cancelled) }
  private func finish(_ reason: InputFailure) {
    let currentTail = state.withLock {
      if failure == nil { failure = reason }
      return tail
    }
    bootstrap.cancelProbe()
    currentTail?.cancel()
  }
  func interrupt() {
    bootstrap.interrupt()
    state.withLock { tail }?.interrupt()
  }
  func join() async { await state.withLock { tail }?.join() }
  deinit { cancel() }
}

private final class RecordingProbeTail: @unchecked Sendable {
  let start: UInt64
  private let end: UInt64
  private let input: HTTPInput
  private let pacer: RecordingProbePacer
  private final class OpenFailure: @unchecked Sendable {
    private let lock = NSLock()
    private var value: InputFailure?
    func store(_ error: Error) { lock.withLock { value = error as? InputFailure ?? .ioError } }
    var current: InputFailure? { lock.withLock { value } }
  }
  private let opening: Task<Void, Never>
  private let failure: OpenFailure
  private var bytes = Data()
  init(input: HTTPInput, start: UInt64, end: UInt64, pacer: RecordingProbePacer) {
    self.pacer = pacer
    self.input = input
    self.start = start
    self.end = end
    let failure = OpenFailure()
    self.failure = failure
    opening = Task {
      do { _ = try await input.open() } catch {
        failure.store(error)
        input.cancel()
      }
    }
  }
  func read(at cursor: UInt64, maximum: Int) -> InputRead {
    guard cursor >= start else { return .failure(.invalidRequest) }
    guard cursor < end else { return .end }
    let index = Int(cursor - start)
    while index > bytes.count {
      let result = receive(min(65536, index - bytes.count))
      if case .bytes = result { continue }
      return result
    }
    if index < bytes.count {
      let count = min(maximum, bytes.count - index)
      return .bytes(bytes.subdata(in: index..<(index + count)), offset: cursor)
    }
    return receive(min(maximum, Int(end - cursor)))
  }
  private func receive(_ maximum: Int) -> InputRead {
    let cursor = start + UInt64(bytes.count)
    let reserved = pacer.acquire(maximum)
    guard reserved > 0 else { return .failure(.cancelled) }
    let result = input.rawRead(reserved, coalescing: true)
    pacer.refund(reserved - result.byteCount)
    if let error = failure.current { return .failure(error) }
    if case .bytes(let data, let offset) = result {
      guard offset == cursor, data.count <= Int(end - cursor) else { return .failure(.ioError) }
      bytes.append(data)
    }
    return result
  }
  func cancel() {
    input.cancel()
    opening.cancel()
  }
  func interrupt() { input.rawInterrupt() }
  func join() async {
    await opening.value
    await input.join()
  }
}

final class RecordingProbePacer: @unchecked Sendable {
  private let condition = NSCondition()
  private let rate = Double(2 * 1024 * 1024)
  private let burst = 65536
  private var available = Double(65536)
  private var updated = ContinuousClock.now
  private var cancelled = false
  func acquire(_ maximum: Int) -> Int {
    let count = min(maximum, burst)
    guard count > 0 else { return 0 }
    condition.lock()
    defer { condition.unlock() }
    while !cancelled {
      let now = ContinuousClock.now
      let elapsed = updated.duration(to: now).components
      let seconds = Double(elapsed.seconds) + Double(elapsed.attoseconds) / 1e18
      available = min(Double(burst), available + seconds * rate)
      updated = now
      if available >= Double(count) {
        available -= Double(count)
        return count
      }
      _ = condition.wait(until: Date(timeIntervalSinceNow: (Double(count) - available) / rate))
    }
    return 0
  }
  func refund(_ count: Int) {
    guard count > 0 else { return }
    condition.withLock {
      available = min(Double(burst), available + Double(count))
      condition.broadcast()
    }
  }
  func cancel() {
    condition.withLock {
      cancelled = true
      condition.broadcast()
    }
  }
}

extension InputRead {
  fileprivate var byteCount: Int {
    if case .bytes(let data, _) = self { return data.count }
    return 0
  }
}
