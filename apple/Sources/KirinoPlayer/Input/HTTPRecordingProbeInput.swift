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

  init(
    input: HTTPInput, initialOffset: UInt64? = 0,
    maximumInitializationBytes: Int = 16 * 1024 * 1024 + MediaTransport.probePrefixBytes,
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

  func readPlayback(_ maximum: Int, whileWaiting: (() -> Void)? = nil) -> InputRead {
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
    let result = input.rawRead(maximum, whileWaiting: whileWaiting)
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
      let result = input.rawRead(Int(cursor) + wanted - snapshot.1, coalescing: true)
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
    currentProbe?.cancel()
  }

  func cancelProbe() {
    state.withLock { probing = false }
    input?.rawInterrupt()
  }

  func probeHead() -> Data {
    consumption.lock()
    defer { consumption.unlock() }
    return state.withLock { prefixStart == 0 ? head : Data() }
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
  private let window: RecordingProbeWindow
  private let state = NSLock()
  private let reading = NSLock()
  private var cursor: UInt64 = 0
  private var failure: InputFailure?
  private var tailStart: UInt64?
  var capabilities: InputCapabilities { bootstrap.capabilities }
  var identityWitness: InputWitness { bootstrap.witness }

  init(bootstrap: HTTPRecordingBootstrap, tailFactory: @escaping HTTPRecordingBootstrap.TailFactory)
  {
    self.bootstrap = bootstrap
    window = RecordingProbeWindow(bootstrap: bootstrap, factory: tailFactory)
  }

  func open() async throws -> InputCapabilities {
    if let failure = state.withLock({ failure }) { throw failure }
    return capabilities
  }

  func read(_ maximum: Int) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    reading.lock()
    defer { reading.unlock() }
    let snapshot = state.withLock { (failure, cursor, tailStart) }
    if let failure = snapshot.0 { return .failure(failure) }
    let result =
      snapshot.2 != nil
      ? window.read(at: snapshot.1, maximum: maximum)
      : bootstrap.readHead(at: snapshot.1, maximum: maximum)
    return state.withLock {
      if let failure { return .failure(failure) }
      if case .failure(let error) = result { failure = error }
      if case .bytes(let bytes, let offset) = result { cursor = offset + UInt64(bytes.count) }
      return result
    }
  }

  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    reading.lock()
    defer { reading.unlock() }
    let snapshot = state.withLock { (failure, cursor, tailStart) }
    if let failure = snapshot.0 { return .init(status: failure.status, actual_offset: -1) }
    guard let length = capabilities.length,
      let target = inputSeekPosition(offset, whence: whence, cursor: snapshot.1, length: length)
    else { return .init(status: KIRINO_INVALID_DATA, actual_offset: -1) }
    if whence == KIRINO_SEEK_END, offset < 0 {
      guard length - target <= UInt64(KIRINO_RECORDING_ENDPOINT_BYTES) else {
        return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1)
      }
      do { try window.selectSuffix(start: target) } catch {
        let error = error as? InputFailure ?? .ioError
        state.withLock { if failure == nil { failure = error } }
        return .init(status: error.status, actual_offset: -1)
      }
    } else if let start = snapshot.2 {
      guard target >= start else { return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1) }
    } else {
      guard target < min(length, UInt64(KIRINO_RECORDING_ENDPOINT_BYTES)) || target == length
      else { return .init(status: KIRINO_UNSUPPORTED, actual_offset: -1) }
    }
    return state.withLock {
      if let failure { return .init(status: failure.status, actual_offset: -1) }
      if whence == KIRINO_SEEK_END, offset < 0 { tailStart = target }
      cursor = target
      return .init(status: KIRINO_OK, actual_offset: Int64(target))
    }
  }

  func invalidate() { finish(.unsupported) }
  func cancel() { finish(.cancelled) }
  private func finish(_ reason: InputFailure) {
    state.withLock { if failure == nil { failure = reason } }
    window.cancel()
    bootstrap.cancelProbe()
  }
  func interrupt() {
    bootstrap.interrupt()
    window.interrupt()
  }
  func join() async { await window.join() }
  deinit { cancel() }
}

private struct ProbeInterval {
  let lower: UInt64
  let upper: UInt64
}

private struct RetainedProbeBytes {
  let interval: ProbeInterval
  let bytes: Data

  func read(at cursor: UInt64, maximum: Int) -> InputRead? {
    guard cursor >= interval.lower, cursor < interval.upper else { return nil }
    let index = Int(cursor - interval.lower)
    let count = min(maximum, bytes.count - index)
    return .bytes(bytes.subdata(in: index..<(index + count)), offset: cursor)
  }
}

private final class RecordingProbeWindow: @unchecked Sendable {
  private final class Transfer: @unchecked Sendable {
    let interval: ProbeInterval
    let input: HTTPInput
    let opening: Task<Void, Never>
    var bytes = Data()

    init(interval: ProbeInterval, input: HTTPInput) {
      self.interval = interval
      self.input = input
      final class OpeningFailure: @unchecked Sendable {
        let lock = NSLock()
        var error: InputFailure?
      }
      let result = OpeningFailure()
      opening = Task {
        do { _ = try await input.open() } catch {
          result.lock.withLock { result.error = error as? InputFailure ?? .ioError }
          input.cancel()
        }
      }
      openingFailure = { result.lock.withLock { result.error } }
    }
    private let openingFailure: @Sendable () -> InputFailure?

    func receive() -> InputRead {
      let cursor = interval.lower + UInt64(bytes.count)
      if cursor == interval.upper { return .end }
      let result = input.rawRead(min(65536, Int(interval.upper - cursor)), coalescing: true)
      if let failure = openingFailure() { return .failure(failure) }
      switch result {
      case .bytes(let data, let offset):
        guard offset == cursor, !data.isEmpty, UInt64(data.count) <= interval.upper - cursor
        else { return .failure(.ioError) }
        bytes.append(data)
      case .end: return .failure(.ioError)
      default: break
      }
      return result
    }
    func cancel() {
      input.cancel()
      opening.cancel()
    }
    func join() async {
      await opening.value
      await input.join()
    }
  }

  private let bootstrap: HTTPRecordingBootstrap
  private let factory: HTTPRecordingBootstrap.TailFactory
  private let end: UInt64
  private let state = NSLock()
  private var failure: InputFailure?
  private var transfers: [Transfer] = []
  private var retiring: [Task<Void, Never>] = []
  private var active: Transfer?
  private var start: UInt64?
  private var segments: [RetainedProbeBytes] = []

  init(bootstrap: HTTPRecordingBootstrap, factory: @escaping HTTPRecordingBootstrap.TailFactory) {
    self.bootstrap = bootstrap
    self.factory = factory
    end = bootstrap.capabilities.length!
  }

  func selectSuffix(start target: UInt64) throws {
    if let error = state.withLock({ failure }) { throw error }
    if let start, target > start { throw InputFailure.unsupported }
    if let transfer = state.withLock({ active }) {
      while UInt64(transfer.bytes.count) < transfer.interval.upper - transfer.interval.lower {
        if let error = state.withLock({ failure }) { throw error }
        switch transfer.receive() {
        case .bytes, .control: continue
        case .failure(let error): throw error
        case .end: throw InputFailure.ioError
        }
      }
      if let error = retain(transfer) { throw error }
    }
    if start == nil {
      let head = bootstrap.probeHead()
      if !head.isEmpty {
        segments.append(.init(interval: .init(lower: 0, upper: UInt64(head.count)), bytes: head))
      }
    }
    start = target
  }

  private func retain(_ transfer: Transfer) -> InputFailure? {
    completion: while true {
      if let error = state.withLock({ failure }) { return error }
      switch transfer.input.rawRead(1) {
      case .end: break completion
      case .control: continue
      case .failure(let error): return error
      case .bytes: return .ioError
      }
    }
    segments.append(.init(interval: transfer.interval, bytes: transfer.bytes))
    segments.sort { $0.interval.lower < $1.interval.lower }
    state.withLock {
      active = nil
      let task = Task { [self] in
        await transfer.join()
        state.withLock { transfers.removeAll { $0 === transfer } }
      }
      retiring.append(task)
    }
    return nil
  }

  func read(at cursor: UInt64, maximum: Int) -> InputRead {
    guard let start, cursor >= start else { return .failure(.invalidRequest) }
    while true {
      if let error = state.withLock({ failure }) { return .failure(error) }
      if cursor >= end { return .end }
      if let cached = segments.first(where: {
        cursor >= $0.interval.lower && cursor < $0.interval.upper
      }) {
        return cached.read(at: cursor, maximum: maximum)!
      }
      if let transfer = state.withLock({ active }) {
        let cachedEnd = transfer.interval.lower + UInt64(transfer.bytes.count)
        if cursor >= transfer.interval.lower, cursor < cachedEnd {
          let index = Int(cursor - transfer.interval.lower)
          let count = min(maximum, transfer.bytes.count - index)
          return .bytes(transfer.bytes.subdata(in: index..<(index + count)), offset: cursor)
        }
        switch transfer.receive() {
        case .bytes:
          if UInt64(transfer.bytes.count) == transfer.interval.upper - transfer.interval.lower,
            let error = retain(transfer)
          {
            return .failure(error)
          }
        case .control: return .control
        case .failure(let error): return .failure(error)
        case .end: return .failure(.ioError)
        }
        continue
      }
      var lower = start
      for segment in segments {
        if segment.interval.upper <= lower { continue }
        if segment.interval.lower > lower { break }
        lower = segment.interval.upper
      }
      let upper = segments.first(where: { $0.interval.lower > lower })?.interval.lower ?? end
      let interval = ProbeInterval(lower: lower, upper: min(upper, end))
      let error = state.withLock { () -> InputFailure? in
        if let failure { return failure }
        let transfer = Transfer(
          interval: interval, input: factory(interval.lower, interval.upper - 1))
        transfers.append(transfer)
        active = transfer
        return nil
      }
      if let error { return .failure(error) }
    }
  }

  func cancel() {
    let current = state.withLock {
      failure = .cancelled
      return transfers
    }
    for transfer in current { transfer.cancel() }
  }
  func interrupt() {
    let current = state.withLock { transfers }
    for transfer in current { transfer.input.rawInterrupt() }
  }
  func join() async {
    let snapshot = state.withLock { (transfers, retiring) }
    for transfer in snapshot.0 { await transfer.join() }
    for task in snapshot.1 { await task.value }
  }
}
