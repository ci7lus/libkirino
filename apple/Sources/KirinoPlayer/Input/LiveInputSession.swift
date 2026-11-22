// SPDX-License-Identifier: MPL-2.0
import Foundation

public struct LiveInputConfiguration: Sendable {
  public let maxTotalBytes, inputBufferBytes, liveReaderBytes, dvrIngressBytes: Int
  public init(
    maxTotalBytes: Int, inputBufferBytes: Int = 65536,
    liveReaderBytes: Int = 262144, dvrIngressBytes: Int = 262144
  ) {
    self.maxTotalBytes = maxTotalBytes
    self.inputBufferBytes = inputBufferBytes
    self.liveReaderBytes = liveReaderBytes
    self.dvrIngressBytes = dvrIngressBytes
  }
  public init(
    forDVR configuration: DVRConfiguration, inputBufferBytes: Int = 65536,
    liveReaderBytes: Int = 262144, dvrIngressBytes: Int = 262144
  ) throws {
    _ = try configuration.native
    var total = configuration.resourceLimits.maxTotalBytes
    for bytes in [inputBufferBytes, liveReaderBytes, dvrIngressBytes] {
      let (sum, overflow) = total.addingReportingOverflow(bytes)
      guard bytes > 0, !overflow else {
        throw DVRFailure.precondition(
          .invalidConfiguration, operation: .configuration, stage: .configuration)
      }
      total = sum
    }
    self.init(
      maxTotalBytes: total, inputBufferBytes: inputBufferBytes,
      liveReaderBytes: liveReaderBytes, dvrIngressBytes: dvrIngressBytes)
  }
}
public struct LiveInputStatistics: Sendable {
  public let activeHTTPRequests: Int
  public let connectionRevision: UInt64
  public let residentBytes, reservedBytes, peakBytes: Int
  public let subscriberQueueBytes: Int
  /// Bytes lost because capture fell behind the broadcast.
  public let discardedCaptureBytes: Int
  public let playbackReader: PlaybackInputQueueState?
}
enum LiveReceptionState: Sendable, Equatable {
  case absent
  case receiving(source: PlaybackSourceID, revision: UInt64)
  case ended(revision: UInt64)
  case failed(revision: UInt64, DVRInputFailureReason)
}
private final class LiveReceptionEnd: @unchecked Sendable {
  private let lock = NSLock()
  private var value: LiveReceptionState?
  func finish(_ value: LiveReceptionState) {
    lock.withLock { if self.value == nil { self.value = value } }
  }
  var state: LiveReceptionState? { lock.withLock { value } }
}
private final class LiveConnection: @unchecked Sendable {
  #if DEBUG
    func publishDiagnostic(
      _ publisher: InputDiagnosticPublisher,
      budget: LiveInputBudget, force: Bool = false
    ) {
      let now = diagnosticUptime()
      let old = publisher.load()
      guard old.connectionRevision == revision,
        force || now - old.observedAt >= 1_000_000_000
      else { return }
      var value = input.diagnosticSnapshot()
      value.connectionRevision = revision
      let queues = fanout.diagnosticQueueBytes()
      value.playbackQueueBytes = queues.playback
      value.captureQueueBytes = queues.capture
      value.discardedCaptureBytes = fanout.discardedCaptureBytes
      let reserved = budget.diagnosticReservations()
      value.reservedBytes = reserved.used
      value.peakReservedBytes = reserved.peak
      publisher.publish(value, revision: revision)
    }
  #endif
  let input: HTTPInput
  let identity: SourceIdentity
  let fanout = LiveInputFanout()
  let terminal = LiveReceptionEnd()
  let reservation: LiveInputReservation
  let revision: UInt64
  var opening: Task<InputCapabilities, Error>?
  var pump: Task<Void, Never>?
  init(
    request: HTTPRequest, configuration: LiveInputConfiguration,
    budget: LiveInputBudget, revision: UInt64, connectionTimeout: TimeInterval, forDVR: Bool
  ) throws {
    if forDVR {
      reservation = try budget.reserveForDVR(
        configuration.inputBufferBytes, operation: .start, stage: .captureAttach)
    } else {
      reservation = try budget.reserve(configuration.inputBufferBytes)
    }
    input = HTTPInput(
      request: request, capacity: configuration.inputBufferBytes,
      connectionTimeout: connectionTimeout)
    identity = try SourceIdentity()
    self.revision = revision
  }
}

public actor LiveInputSession {
  #if DEBUG
    nonisolated let diagnosticPublisher = InputDiagnosticPublisher()
  #endif
  let request: HTTPRequest
  private weak var dvr: DVRSession?
  func registerDVR(_ owner: DVRSession) throws {
    guard dvr == nil || dvr === owner else {
      throw DVRFailure.precondition(.operationInProgress, operation: .start, stage: .configuration)
    }
    dvr = owner
  }
  func registeredDVR() -> DVRSession? { dvr }
  func unregisterDVR(_ owner: DVRSession) { if dvr === owner { dvr = nil } }
  private let connectionTimeout: TimeInterval
  private let configuration: LiveInputConfiguration
  nonisolated let budget: LiveInputBudget
  private var connection: LiveConnection?
  private var lastTerminal: LiveReceptionState?
  private var closing: Task<Void, Never>?
  private var subscribers: [UUID: LiveInputKind] = [:]
  private var revision: UInt64 = 0
  public init(request: HTTPRequest, configuration: LiveInputConfiguration) throws {
    try self.init(request: request, configuration: configuration, connectionTimeout: 60)
  }
  init(
    request: HTTPRequest, configuration: LiveInputConfiguration, connectionTimeout: TimeInterval
  ) throws {
    self.connectionTimeout = connectionTimeout
    guard request.kind == .live, configuration.maxTotalBytes > 0,
      configuration.inputBufferBytes > 0, configuration.liveReaderBytes > 0,
      configuration.dvrIngressBytes > 0,
      configuration.inputBufferBytes <= configuration.maxTotalBytes,
      configuration.liveReaderBytes <= configuration.maxTotalBytes,
      configuration.dvrIngressBytes <= configuration.maxTotalBytes
    else {
      throw InputFailure.invalidRequest
    }
    self.request = request
    self.configuration = configuration
    budget = LiveInputBudget(configuration.maxTotalBytes)
  }
  func attach(_ kind: LiveInputKind) async throws -> LiveInputLease {
    let id = UUID()
    return try await withTaskCancellationHandler {
      try await attach(kind, id: id)
    } onCancel: {
      Task { await self.detach(id) }
    }
  }
  private func attach(_ kind: LiveInputKind, id: UUID) async throws -> LiveInputLease {
    await closing?.value
    guard !Task.isCancelled else { throw InputFailure.cancelled }
    guard !subscribers.values.contains(kind) else {
      throw InputFailure.invalidRequest
    }
    let capacity =
      kind == .livePlayback ? configuration.liveReaderBytes : configuration.dvrIngressBytes
    let current: LiveConnection
    let queue: InputBuffer
    do {
      let reservation: LiveInputReservation
      if kind == .captureFeed {
        reservation = try budget.reserveForDVR(capacity, operation: .start, stage: .captureAttach)
      } else {
        reservation = try budget.reserve(capacity)
      }
      if connection == nil {
        guard revision < UInt64.max else { throw InputFailure.noMemory }
        revision += 1
        connection = try LiveConnection(
          request: request, configuration: configuration,
          budget: budget, revision: revision, connectionTimeout: connectionTimeout,
          forDVR: kind == .captureFeed)
        lastTerminal = nil
        #if DEBUG
          diagnosticPublisher.activate(revision: revision)
        #endif
      }
      current = connection!
      queue = current.fanout.add(id, kind: kind, capacity: capacity, reservation: reservation)
    }
    #if DEBUG
      current.publishDiagnostic(diagnosticPublisher, budget: budget, force: true)
    #endif
    let offset = queue.position
    subscribers[id] = kind
    if current.opening == nil {
      current.opening = Task { try await current.input.open() }
    }
    do {
      let capabilities = try await current.opening!.value
      guard !Task.isCancelled, subscribers[id] != nil, connection === current else {
        throw InputFailure.cancelled
      }
      if current.pump == nil {
        #if DEBUG
          let diagnosticPublisher = self.diagnosticPublisher
          let diagnosticBudget = budget
        #endif
        current.pump = Task {
          await withCheckedContinuation { continuation in
            DispatchQueue(label: "io.github.ci7lus.libkirino.live-receive").async {
              while true {
                switch current.input.read(4096) {
                case .bytes(let data, let offset):
                  current.fanout.publish(data, offset: offset)
                  #if DEBUG
                    current.publishDiagnostic(diagnosticPublisher, budget: diagnosticBudget)
                  #endif
                case .control: continue
                case .end:
                  current.terminal.finish(.ended(revision: current.revision))
                  current.fanout.finish()
                  #if DEBUG
                    current.publishDiagnostic(
                      diagnosticPublisher, budget: diagnosticBudget, force: true)
                  #endif
                  continuation.resume()
                  return
                case .failure(let error):
                  current.terminal.finish(.failed(revision: current.revision, .init(error)))
                  current.fanout.finish(error)
                  #if DEBUG
                    current.publishDiagnostic(
                      diagnosticPublisher, budget: diagnosticBudget, force: true)
                  #endif
                  continuation.resume()
                  return
                }
              }
            }
          }
        }
      }
      let driver = SharedLiveInput(
        queue: queue, owner: self, id: id,
        capabilities: capabilities, witness: current.input.identityWitness
      )
      return LiveInputLease(
        id: id, kind: kind, receptionID: current.revision,
        connectionRevision: current.revision, sourceID: current.identity.id,
        startOffset: offset, identity: current.identity, driver: driver)
    } catch {
      await detach(id)
      throw error
    }
  }
  func detach(_ lease: LiveInputLease, drain: Bool = false) async {
    await detach(lease.id, drain: drain)
  }
  func detach(_ id: UUID, drain: Bool = false) async {
    guard subscribers.removeValue(forKey: id) != nil else {
      await closing?.value
      return
    }
    connection?.fanout.remove(id, drain: drain)
    guard subscribers.isEmpty, let old = connection else { return }
    lastTerminal = old.terminal.state
    connection = nil
    old.input.cancel()
    #if DEBUG
      old.publishDiagnostic(diagnosticPublisher, budget: budget, force: true)
    #endif
    let joined = Task {
      _ = try? await old.opening?.value
      await old.pump?.value
      await old.input.join()
      withExtendedLifetime(old.reservation) {}
    }
    closing = joined
    await joined.value
  }
  #if DEBUG
    func stopLivePlaybackForTesting() { connection?.fanout.stopLivePlaybackForTesting() }
  #endif
  func receptionState() -> LiveReceptionState {
    guard let connection else { return lastTerminal ?? .absent }
    return connection.terminal.state
      ?? .receiving(source: connection.identity.id, revision: connection.revision)
  }
  public func statistics() -> LiveInputStatistics {
    let counts = budget.statistics
    return LiveInputStatistics(
      activeHTTPRequests: connection == nil ? 0 : 1,
      connectionRevision: revision, residentBytes: counts.resident, reservedBytes: counts.used,
      peakBytes: counts.peak, subscriberQueueBytes: connection?.fanout.bufferedBytes ?? 0,
      discardedCaptureBytes: connection?.fanout.discardedCaptureBytes ?? 0,
      playbackReader: connection?.fanout.playbackState)
  }
}
