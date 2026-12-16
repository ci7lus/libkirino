// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class RemoteRecordingInput: @unchecked Sendable {
  let cache: RemoteRecordingCache
  private let request: HTTPRequest
  private let connectionTimeout: TimeInterval
  private let capacity: Int
  private let lock = NSLock()
  private var input: HTTPInput?
  private var closed = false
  private var received: Range<UInt64> = 0..<0
  private var baseline: HTTPIdentityWitness?
  private let sourceContext: PlaybackSourceContext?
  private var revision: UInt64 = 0
  private enum TransportAdmission {
    case pending([(Data, UInt64)], Int)
    case ts
    // The cache stores TS only; other inputs read through without caching.
    // The classification prefix stays available for its own replay.
    case bypass([(Data, UInt64)])
  }
  private var transport: TransportAdmission = .pending([], 0)
  #if DEBUG
    private var diagnosticReadMode: String?
    func diagnosticSnapshot() -> InputDiagnosticSnapshot {
      let captured = lock.withLock { (input, revision, closed, diagnosticReadMode) }
      var value =
        captured.0?.diagnosticSnapshot()
        ?? .init(observedAt: diagnosticUptime(), sourceKind: "httpRecording")
      value.connectionRevision = captured.1
      value.readMode = captured.3
      if captured.2 { value.phase = "cancelled" }
      guard lock.withLock({ revision == captured.1 }) else {
        return .init(observedAt: diagnosticUptime(), sourceKind: "httpRecording")
      }
      return value
    }
  #endif
  init(
    request: HTTPRequest, identity: SourceIdentity, configuration: DVRConfiguration,
    capacity: Int, connectionTimeout: TimeInterval = 60,
    sourceContext: PlaybackSourceContext? = nil
  ) throws {
    self.sourceContext = sourceContext
    self.connectionTimeout = connectionTimeout
    self.request = request
    self.capacity = capacity
    cache = try RemoteRecordingCache(identity: identity, configuration: configuration)
  }
  func openFresh(deferredUntilSeek: Bool = false) async throws -> OpenedRawInput {
    let old = lock.withLock { input }
    old?.cancel()
    await old?.join()
    let driver = try lock.withLock { () throws -> HTTPInput in
      guard !closed else { throw InputFailure.cancelled }
      let expected: HTTPIdentityWitness?
      if let baseline {
        expected = baseline
      } else if case .http(let witness) = sourceContext?.witness {
        expected = witness
      } else {
        expected = nil
      }
      let driver = HTTPInput(
        request: request, capacity: capacity, expected: expected,
        connectionTimeout: connectionTimeout, deferredUntilSeek: deferredUntilSeek)
      input = driver
      received = 0..<0
      revision += 1
      transport = .pending([], 0)
      return driver
    }
    do {
      _ = try await withTaskCancellationHandler {
        try await driver.open()
      } onCancel: {
        driver.cancel()
      }
      guard !Task.isCancelled else { throw InputFailure.cancelled }
      try sourceContext?.accept(driver.identityWitness)
      lock.withLock { if case .http(let witness) = driver.identityWitness { baseline = witness } }
      return try opened(reader: RemoteRecordingReader(owner: self, cursor: 0), clock: nil)
    } catch {
      driver.cancel()
      await driver.join()
      throw error
    }
  }
  func makeReader(at time: PlaybackTime, serviceID: UInt16? = nil) async throws
    -> RecordingCacheAdmission
  {
    let (input, baseline) = lock.withLock { (self.input, self.baseline) }
    guard let input, let baseline, baseline.rangeValidated, input.hasValidatedResponse,
      let reader = try cache.admit(at: time)
    else { return .miss }
    let clock = reader.clock
    let begin = clock.native.bootstrap_begin
    let source = reader.source
    let end = source.info!(source.context).length
    guard serviceID == nil || serviceID == clock.native.ts_service_id,
      lock.withLock({ self.input === input && received.upperBound == end })
    else { return .miss }
    let evidence = sourceContext?.witness?.evidence ?? InputWitness.http(baseline).evidence
    if evidence.confidence != .verified {
      guard let range = input.validatedResponseRange, range.contains(begin), end <= range.upperBound
      else { return .miss }
    }
    let driver = RemoteRecordingReader(owner: self, cursor: begin, replay: reader)
    return .hit(try opened(reader: driver, clock: clock), clock)
  }
  private func opened(reader: RemoteRecordingReader, clock: DVRClockBinding?) throws
    -> OpenedRawInput
  {
    let evidence =
      try sourceContext?.accept(reader.identityWitness) ?? reader.identityWitness.evidence
    return OpenedRawInput(
      driver: reader, identity: cache.identity,
      identityEvidence: evidence, connection: lock.withLock { revision },
      isPrimary: true, dvrClock: clock)
  }
  var currentHTTPInput: HTTPInput? { lock.withLock { input } }
  var recordingCacheByteRange: Range<UInt64>? {
    lock.withLock {
      // A fresh response can still have the previous ring until the first TS feed.
      guard !closed, case .ts = transport, !received.isEmpty else { return nil }
      return cache.retainedRange
    }
  }
  var capabilities: InputCapabilities {
    lock.withLock { input?.capabilities ?? .init(finite: true, seekable: false, length: nil) }
  }
  var witness: InputWitness { lock.withLock { input?.identityWitness ?? .unobserved } }
  func confirm(_ observed: MediaTransport) throws {
    try lock.withLock {
      guard !closed else { throw InputFailure.cancelled }
      guard case .pending(let chunks, _) = transport else { return }
      if observed == .ts {
        for (bytes, offset) in chunks { cache.feed(bytes, at: offset) }
        transport = .ts
      } else {
        transport = .bypass(chunks)
      }
    }
  }
  func read(at cursor: UInt64, maximum: Int, whileWaiting: (() -> Void)? = nil) -> InputRead {
    let (input, tail) = lock.withLock { (self.input, received.upperBound) }
    #if DEBUG
      lock.withLock { diagnosticReadMode = cursor < tail ? "cacheReplay" : "network" }
    #endif
    guard let input else { return .failure(.cancelled) }
    if cursor < tail {
      return lock.withLock {
        let retained: [(Data, UInt64)]
        switch transport {
        case .pending(let chunks, _), .bypass(let chunks): retained = chunks
        case .ts: retained = []
        }
        if let chunk = retained.first(where: {
          $0.1 <= cursor && cursor - $0.1 < UInt64($0.0.count)
        }) {
          let begin = Int(cursor - chunk.1)
          return .bytes(
            chunk.0.subdata(in: begin..<min(chunk.0.count, begin + maximum)), offset: cursor)
        }
        let count = Int(min(UInt64(maximum), tail - cursor))
        return cache.copy(at: cursor, maximum: count) ?? .failure(.ioError)
      }
    }
    guard cursor == tail else { return .failure(.invalidRequest) }
    let result = input.read(min(maximum, 4096), whileWaiting: whileWaiting)
    if case .bytes(let data, let offset) = result {
      return lock.withLock {
        switch transport {
        case .pending(var chunks, let bytes):
          guard data.count <= MediaTransport.probePrefixBytes - bytes else {
            return .failure(.resourceLimit)
          }
          chunks.append((data, offset))
          transport = .pending(chunks, bytes + data.count)
        case .ts: cache.feed(data, at: offset)
        case .bypass: break
        }
        let begin = offset == received.upperBound ? received.lowerBound : offset
        received = begin..<(offset + UInt64(data.count))
        return result
      }
    }
    return result
  }
  func seek(_ offset: Int64, whence: KirinoSeekWhence, cursor: UInt64) -> KirinoSeekResult {
    let (input, range) = lock.withLock { (self.input, received) }
    guard let input, let length = input.capabilities.length,
      let position = inputSeekPosition(offset, whence: whence, cursor: cursor, length: length)
    else {
      return KirinoSeekResult(status: KIRINO_UNSUPPORTED, actual_offset: -1)
    }
    if input.hasValidatedResponse,
      position == range.upperBound
        || (range.contains(position) && cache.copy(at: position, maximum: 1) != nil)
    {
      return KirinoSeekResult(status: KIRINO_OK, actual_offset: Int64(position))
    }
    let result = input.seek(Int64(position), whence: KIRINO_SEEK_SET)
    if result.status == KIRINO_OK {
      let start = UInt64(result.actual_offset)
      lock.withLock { received = start..<start }
    }
    return result
  }
  func interrupt() { lock.withLock { input }?.interrupt() }
  func close() async {
    let input = lock.withLock {
      closed = true
      let old = self.input
      self.input = nil
      return old
    }
    kirino_remote_cache_cancel(cache.handle)
    input?.cancel()
    await input?.join()
  }
  deinit { input?.cancel() }
}
private final class RemoteRecordingReader: InputDriver, @unchecked Sendable {
  private let owner: RemoteRecordingInput
  private let lock = NSLock()
  private var cursor: UInt64
  private var cancelled = false
  private var replay: RemoteCacheReader?
  init(owner: RemoteRecordingInput, cursor: UInt64, replay: RemoteCacheReader? = nil) {
    self.owner = owner
    self.cursor = cursor
    self.replay = replay
  }
  var capabilities: InputCapabilities { owner.capabilities }
  var identityWitness: InputWitness { owner.witness }
  func open() async throws -> InputCapabilities { capabilities }
  func read(_ maximum: Int) -> InputRead { read(maximum, whileWaiting: nil) }
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead {
    guard maximum > 0 else { return .failure(.invalidRequest) }
    let (cancelled, cursor, replay) = lock.withLock { (self.cancelled, self.cursor, self.replay) }
    guard !cancelled else { return .failure(.cancelled) }
    var result =
      replay?.read(maximum)
      ?? owner.read(at: cursor, maximum: maximum, whileWaiting: whileWaiting)
    if replay != nil, result == .end {
      lock.withLock { self.replay = nil }
      result = owner.read(at: cursor, maximum: maximum, whileWaiting: whileWaiting)
    }
    return lock.withLock {
      guard !self.cancelled else { return .failure(.cancelled) }
      if case .bytes(let data, let offset) = result { self.cursor = offset + UInt64(data.count) }
      return result
    }
  }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    lock.withLock {
      guard !cancelled else { return .init(status: KIRINO_CANCELLED, actual_offset: -1) }
      let result =
        replay.map { $0.source.seek!($0.source.context, offset, whence) }
        ?? owner.seek(offset, whence: whence, cursor: cursor)
      if result.status == KIRINO_OK { cursor = UInt64(result.actual_offset) }
      return result
    }
  }
  func cancel() {
    lock.withLock {
      cancelled = true
      if let replay { replay.source.cancel?(replay.source.context) }
    }
    owner.interrupt()
  }
  func interrupt() {
    lock.withLock { if let replay { kirino_dvr_reader_interrupt(replay.handle) } }
    owner.interrupt()
  }
}
