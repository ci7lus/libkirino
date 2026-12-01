// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

/// Every URLSession that reads a source uses this configuration.
func httpSessionConfiguration(connectionTimeout: TimeInterval) -> URLSessionConfiguration {
  let configuration = URLSessionConfiguration.ephemeral
  configuration.timeoutIntervalForRequest = max(60, connectionTimeout)
  configuration.timeoutIntervalForResource = max(
    configuration.timeoutIntervalForResource, connectionTimeout)
  configuration.urlCache = nil
  configuration.httpCookieStorage = nil
  configuration.urlCredentialStorage = nil
  configuration.requestCachePolicy = .reloadIgnoringLocalCacheData
  return configuration
}

final class HTTPInput: InputDriver, @unchecked Sendable {
  // The producer owns its connection, never this facade. Last source release
  // therefore cancels a producer even while its queue is full.
  private let connection: HTTPConnection
  private let bootstrapLock = NSLock()
  private var bootstrap: HTTPRecordingBootstrap?
  init(
    request: HTTPRequest, capacity: Int = 65536, expected: HTTPIdentityWitness? = nil,
    connectionTimeout: TimeInterval = 60, coalescingReads: Bool = false,
    startOffset: UInt64 = 0, rangeEnd: UInt64? = nil, deferredUntilSeek: Bool = false,
    readStallRecoveryDelay: Duration? = nil
  ) {
    connection = HTTPConnection(
      request: request, capacity: capacity, expected: expected,
      connectionTimeout: connectionTimeout, coalescingReads: coalescingReads,
      startOffset: startOffset, rangeEnd: rangeEnd, deferredUntilSeek: deferredUntilSeek,
      readStallRecoveryDelay: readStallRecoveryDelay)
  }
  var capabilities: InputCapabilities { connection.capabilities }
  var identityWitness: InputWitness { connection.identityWitness }
  var platformError: PlaybackPlatformError? { connection.platformError }
  var bytesFetched: Int { connection.bytesFetched }
  var transportBytesReceived: Int64 { connection.transportBytesReceived }
  var peakBufferBytes: Int { connection.peakBufferBytes }
  var waitingReaders: Int { connection.waitingReaders }
  var hasValidatedResponse: Bool { connection.hasValidatedResponse }
  var validatedResponseRange: Range<UInt64>? { connection.validatedResponseRange }
  func setReadStallRecoveryDelay(_ delay: Duration?) { connection.setReadStallRecoveryDelay(delay) }
  #if DEBUG
    func diagnosticSnapshot() -> InputDiagnosticSnapshot { connection.diagnosticSnapshot() }
  #endif
  func open() async throws -> InputCapabilities { try await connection.open() }
  func installRecordingBootstrap(_ value: HTTPRecordingBootstrap) {
    bootstrapLock.withLock { bootstrap = value }
  }
  var recordingBootstrap: HTTPRecordingBootstrap? { bootstrapLock.withLock { bootstrap } }
  func read(_ maximum: Int) -> InputRead { read(maximum, whileWaiting: nil) }
  func read(_ maximum: Int, whileWaiting: (() -> Void)?) -> InputRead {
    if let bootstrap = bootstrapLock.withLock({ bootstrap }) {
      return bootstrap.readPlayback(maximum, whileWaiting: whileWaiting)
    }
    return connection.read(maximum, whileWaiting: whileWaiting)
  }
  func rawRead(
    _ maximum: Int, coalescing: Bool = false, whileWaiting: (() -> Void)? = nil
  ) -> InputRead {
    connection.read(maximum, coalescing: coalescing, whileWaiting: whileWaiting)
  }
  func rawInterrupt() { connection.interrupt() }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    if let bootstrap = bootstrapLock.withLock({ bootstrap }) {
      return bootstrap.seekPlayback(offset, whence: whence)
    }
    return rawSeek(offset, whence: whence)
  }
  func rawSeek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    connection.seek(offset, whence: whence)
  }
  func cancel() {
    bootstrapLock.withLock { bootstrap }?.cancelPlayback()
    connection.cancel()
  }
  func interrupt() { connection.interrupt() }
  func join() async { await connection.join() }
  deinit { connection.cancel() }
}

private struct HTTPTransferInterruption: Error {
  let acceptedBytes: UInt64
}

/// An I/O failure of the HTTP exchange that names what the server or URL loading reported.
struct HTTPOpenFailure: Error {
  let platformError: PlaybackPlatformError
}

private final class HTTPTransfer: NSObject, URLSessionDataDelegate, @unchecked Sendable {
  private let buffer: InputBuffer
  private let validateResponse: @Sendable (HTTPURLResponse, URLRequest?) throws -> UInt64?
  private let didReceiveBytes: @Sendable (Int) -> Void
  private let lock = NSLock()
  private var completion: CheckedContinuation<UInt64, Error>?
  private var result: Result<UInt64, Error>?
  private var cancelled = false
  private var session: URLSession!
  private var task: URLSessionDataTask!
  private var expectedBytes: UInt64?
  private var responseValidated = false
  private var appending = false
  private var completed = false
  private var recoveryRequested = false
  private var lastAcceptedActivity: ContinuousClock.Instant?

  // Never cancels the shared buffer. Completion serializes the final offset.
  func interruptStalledTransfer(after delay: Duration, now: ContinuousClock.Instant = .now) {
    let shouldCancel = lock.withLock {
      guard !cancelled, !completed, !recoveryRequested, responseValidated,
        !appending, let activity = lastAcceptedActivity,
        activity.duration(to: now) >= delay
      else { return false }
      recoveryRequested = true
      return true
    }
    if shouldCancel { cancelTask() }
  }
  #if DEBUG
    fileprivate var cancelTaskForTesting: (@Sendable () -> Void)?
  #endif
  private func cancelTask() {
    #if DEBUG
      if let hook = cancelTaskForTesting {
        hook()
        return
      }
    #endif
    task.cancel()
  }
  private var received: UInt64 = 0
  private var failure: InputFailure?
  private var refusedStatus: Int?

  init(
    configuration: URLSessionConfiguration, request: URLRequest, buffer: InputBuffer,
    validateResponse: @escaping @Sendable (HTTPURLResponse, URLRequest?) throws -> UInt64?,
    didReceiveBytes: @escaping @Sendable (Int) -> Void
  ) {
    self.buffer = buffer
    self.validateResponse = validateResponse
    self.didReceiveBytes = didReceiveBytes
    super.init()
    let queue = OperationQueue()
    queue.maxConcurrentOperationCount = 1
    queue.name = "kirino.http.body"
    session = URLSession(configuration: configuration, delegate: self, delegateQueue: queue)
    task = session.dataTask(with: request)
    task.prefersIncrementalDelivery = true
  }

  var bytesReceived: Int64 { task.countOfBytesReceived }

  func run() async throws -> UInt64 {
    try await withCheckedThrowingContinuation { continuation in
      lock.lock()
      if let result {
        lock.unlock()
        continuation.resume(with: result)
        return
      }
      completion = continuation
      let shouldStart = !cancelled
      lock.unlock()
      if shouldStart { task.resume() }
    }
  }

  func cancel() {
    lock.withLock { cancelled = true }
    buffer.cancel()
    cancelTask()
  }

  func urlSession(
    _ session: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse,
    completionHandler: @escaping @Sendable (URLSession.ResponseDisposition) -> Void
  ) {
    do {
      guard !lock.withLock({ cancelled }) else { throw InputFailure.cancelled }
      guard let response = response as? HTTPURLResponse else { throw InputFailure.ioError }
      expectedBytes = try validateResponse(response, dataTask.currentRequest)
      lock.withLock {
        responseValidated = true
        lastAcceptedActivity = .now
      }
      completionHandler(.allow)
    } catch {
      failure = error as? InputFailure ?? .ioError
      if failure == .ioError, let status = (response as? HTTPURLResponse)?.statusCode,
        !(200...299).contains(status)
      {
        refusedStatus = status
      }
      completionHandler(.cancel)
    }
  }

  func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
    guard failure == nil else { return }
    let admitted = lock.withLock {
      guard !cancelled, !completed, !recoveryRequested else { return false }
      appending = true
      return true
    }
    guard admitted else { return }
    defer { lock.withLock { appending = false } }
    let remaining = min(UInt64(Int64.max), expectedBytes ?? UInt64(Int64.max)) - received
    let accepted = Int(min(UInt64(data.count), remaining))
    if accepted > 0 {
      let bytes = accepted == data.count ? data : Data(data.prefix(accepted))
      guard buffer.appendBlocking(bytes) else {
        cancelTask()
        return
      }
      received += UInt64(accepted)
      lock.withLock { lastAcceptedActivity = .now }
      didReceiveBytes(accepted)
    }
    if accepted != data.count {
      failure = .ioError
      cancelTask()
    }
  }

  func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
    let flags = lock.withLock { () -> (Bool, Bool, Bool)? in
      guard !completed else { return nil }
      completed = true
      return (cancelled, recoveryRequested, responseValidated)
    }
    guard let flags else { return }
    let outcome: Result<UInt64, Error>
    if flags.0 {
      outcome = .failure(InputFailure.cancelled)
    } else if let refusedStatus {
      outcome = .failure(HTTPOpenFailure(platformError: .httpStatus(code: refusedStatus)))
    } else if let failure {
      outcome = .failure(failure)
    } else if let expectedBytes, received == expectedBytes {
      outcome = .success(received)
    } else if flags.2
      && (flags.1 || error == nil && expectedBytes != nil
        || (error as? URLError).map({ [.networkConnectionLost, .timedOut].contains($0.code) })
          == true)
    {
      outcome = .failure(HTTPTransferInterruption(acceptedBytes: received))
    } else if let error = error as NSError? {
      outcome = .failure(
        HTTPOpenFailure(platformError: .nsError(domain: error.domain, code: error.code)))
    } else {
      outcome = .success(received)
    }
    let continuation = lock.withLock {
      result = outcome
      let continuation = completion
      completion = nil
      return continuation
    }
    session.finishTasksAndInvalidate()
    continuation?.resume(with: outcome)
  }

  func urlSession(
    _ session: URLSession, task: URLSessionTask,
    willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
    completionHandler: @escaping @Sendable (URLRequest?) -> Void
  ) {
    guard let from = response.url, let to = request.url else {
      completionHandler(nil)
      return
    }
    completionHandler(requestForHTTPRedirect(from: from, to: to, request: request))
  }
}

private final class HTTPConnection: @unchecked Sendable {
  private enum Phase {
    case idle
    case opening(CheckedContinuation<InputCapabilities, Error>)
    case ready, cancelled
    case failed(PlaybackPlatformError?)
  }
  private enum BodyPlan {
    case sequential(length: UInt64?)
    case segment(start: UInt64, endExclusive: UInt64, total: UInt64)
    case end(total: UInt64)

    var length: UInt64? {
      switch self {
      case .sequential(let length): length
      case .segment(_, _, let total), .end(let total): total
      }
    }
    var bodyBytes: UInt64? {
      switch self {
      case .sequential(let length): length
      case .segment(let start, let end, _): end - start
      case .end: 0
      }
    }
    var range: Bool {
      if case .sequential = self { return false }
      return true
    }
  }
  private let lock = NSLock()
  private let request: HTTPRequest
  private let capacity: Int
  private let coalescingReads: Bool
  private let requestTimeout: TimeInterval
  private var readStallRecoveryDelay: Duration?
  private let configuration: URLSessionConfiguration
  private let startOffset: UInt64
  private let rangeEnd: UInt64?
  private let deferredUntilSeek: Bool
  private var phase = Phase.idle
  private var buffer: InputBuffer
  private var info: InputCapabilities
  private var revision: UInt64 = 0
  private var validatedResponse: (revision: UInt64, range: Range<UInt64>?)?
  private var producer: Task<Void, Never>?
  private var transfer: HTTPTransfer?
  private var validator: HTTPValidator?
  private var representationURL: URL?
  private var fetched = 0
  private var completedTransportBytes: Int64 = 0
  private var peak = 0

  init(
    request: HTTPRequest, capacity: Int, expected: HTTPIdentityWitness?,
    connectionTimeout: TimeInterval, coalescingReads: Bool,
    startOffset: UInt64, rangeEnd: UInt64?, deferredUntilSeek: Bool,
    readStallRecoveryDelay: Duration?
  ) {
    precondition(readStallRecoveryDelay.map { $0 > .zero } ?? true)
    self.readStallRecoveryDelay =
      request.kind == .recording && rangeEnd == nil ? readStallRecoveryDelay : nil
    precondition(capacity > 0 && startOffset <= UInt64(Int64.max))
    precondition(rangeEnd.map { $0 >= startOffset && $0 <= UInt64(Int64.max) } ?? true)
    // Short setup budgets expire through the session deadline and report .limit.
    requestTimeout = max(60, connectionTimeout)
    self.request = request
    self.capacity = capacity
    self.coalescingReads = coalescingReads
    self.startOffset = startOffset
    self.rangeEnd = rangeEnd
    self.deferredUntilSeek = deferredUntilSeek
    buffer = InputBuffer(capacity: capacity, offset: startOffset)
    info = InputCapabilities(
      finite: request.kind == .recording,
      seekable: expected?.rangeValidated ?? false, length: expected?.byteLength)
    validator = expected?.validator
    representationURL = expected?.representationURL
    self.configuration = httpSessionConfiguration(connectionTimeout: connectionTimeout)
  }

  var capabilities: InputCapabilities { lock.withLock { info } }
  var identityWitness: InputWitness {
    lock.withLock {
      .http(
        HTTPIdentityWitness(
          validator: validator, byteLength: info.length,
          rangeValidated: info.seekable, representationURL: representationURL))
    }
  }
  var bytesFetched: Int { lock.withLock { fetched } }
  #if DEBUG
    func diagnosticSnapshot() -> InputDiagnosticSnapshot {
      let (value, capturedBuffer) = lock.withLock {
        var value = InputDiagnosticSnapshot(
          observedAt: diagnosticUptime(),
          sourceKind: request.kind == .live ? "httpLive" : "httpRecording")
        switch phase {
        case .idle: value.phase = "idle"
        case .opening: value.phase = "opening"
        case .ready: value.phase = "ready"
        case .failed: value.phase = "failed"
        case .cancelled: value.phase = "cancelled"
        }
        value.connectionRevision = revision
        value.acceptedBytes = UInt64(fetched)
        value.transportBytes = UInt64(
          completedTransportBytes
            + min(max(0, transfer?.bytesReceived ?? 0), Int64.max - completedTransportBytes))
        value.validatedResponse = validatedResponse?.revision == revision && value.phase == "ready"
        return (value, buffer)
      }
      var result = value
      let buffered = capturedBuffer.diagnosticSnapshot()
      result.bufferedBytes = buffered.bufferedBytes
      result.capacityBytes = buffered.capacityBytes
      result.waitingReaders = buffered.waitingReaders
      if !lock.withLock({ revision == value.connectionRevision }) {
        return .init(observedAt: diagnosticUptime(), sourceKind: value.sourceKind)
      }
      if buffered.phase == "ended" { result.phase = "ended" }
      return result
    }
  #endif
  var transportBytesReceived: Int64 {
    lock.withLock {
      completedTransportBytes
        + min(max(0, transfer?.bytesReceived ?? 0), Int64.max - completedTransportBytes)
    }
  }
  var platformError: PlaybackPlatformError? {
    lock.withLock {
      guard case .failed(let error) = phase else { return nil }
      return error
    }
  }
  var peakBufferBytes: Int { lock.withLock { max(peak, buffer.peakBytes) } }
  var waitingReaders: Int { lock.withLock { buffer.waitingReaders } }
  var hasValidatedResponse: Bool {
    lock.withLock {
      guard case .ready = phase else { return false }
      return validatedResponse?.revision == revision
    }
  }
  var validatedResponseRange: Range<UInt64>? {
    lock.withLock {
      guard case .ready = phase, validatedResponse?.revision == revision else { return nil }
      return validatedResponse?.range
    }
  }

  func open() async throws -> InputCapabilities {
    try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation { continuation in
          lock.lock()
          if case .cancelled = phase {
            lock.unlock()
            continuation.resume(throwing: InputFailure.cancelled)
            return
          }
          guard case .idle = phase,
            ["http", "https"].contains(request.url.scheme?.lowercased() ?? ""),
            request.url.host != nil
          else {
            lock.unlock()
            continuation.resume(throwing: InputFailure.invalidRequest)
            return
          }
          if deferredUntilSeek {
            guard request.kind == .recording, info.seekable, info.length != nil else {
              lock.unlock()
              continuation.resume(throwing: InputFailure.unsupported)
              return
            }
            phase = .ready
            let capabilities = info
            lock.unlock()
            continuation.resume(returning: capabilities)
            return
          }
          phase = .opening(continuation)
          let target = buffer
          let token = revision
          producer = Task {
            await self.pump(buffer: target, revision: token, offset: self.startOffset)
          }
          lock.unlock()
        }
      }, onCancel: { self.cancel() })
  }

  func read(
    _ maximum: Int, coalescing: Bool? = nil, whileWaiting: (() -> Void)? = nil
  ) -> InputRead {
    let (target, token, delay) = lock.withLock { (buffer, revision, readStallRecoveryDelay) }
    let readStarted = ContinuousClock.now
    let minimum = (coalescing ?? coalescingReads) ? capacity : 1
    let callback: (() -> Void)?
    if let delay {
      callback = { [self] in
        whileWaiting?()
        guard readStarted.duration(to: .now) >= delay,
          target.isReadUnsatisfied(maximum: maximum, minimum: minimum)
        else { return }
        // Never retain the connection or buffer lock while cancelling.
        let candidate: HTTPTransfer? = lock.withLock {
          guard token == revision, target === buffer,
            readStallRecoveryDelay == delay,
            case .ready = phase, request.kind == .recording,
            rangeEnd == nil, info.seekable,
            let length = info.length, length > 0
          else { return nil }
          return transfer
        }
        candidate?.interruptStalledTransfer(after: delay)
      }
    } else {
      callback = whileWaiting
    }
    return target.read(
      maximum, minimum: minimum, whileWaiting: callback)
  }
  func setReadStallRecoveryDelay(_ delay: Duration?) {
    precondition(delay.map { $0 > .zero } ?? true)
    lock.withLock {
      readStallRecoveryDelay = request.kind == .recording && rangeEnd == nil ? delay : nil
    }
  }
  func interrupt() { lock.withLock { buffer }.interrupt() }

  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    lock.lock()
    if case .cancelled = phase {
      lock.unlock()
      return KirinoSeekResult(status: KIRINO_CANCELLED, actual_offset: -1)
    }
    guard case .ready = phase, info.seekable, rangeEnd == nil, let length = info.length else {
      lock.unlock()
      return KirinoSeekResult(status: KIRINO_UNSUPPORTED, actual_offset: -1)
    }
    guard
      let position = inputSeekPosition(
        offset, whence: whence, cursor: buffer.position, length: length)
    else {
      lock.unlock()
      return KirinoSeekResult(status: KIRINO_INVALID_DATA, actual_offset: -1)
    }
    let oldBuffer = buffer
    let oldProducer = producer
    let oldTransfer = transfer
    peak = max(peak, oldBuffer.peakBytes)
    revision &+= 1
    let token = revision
    let target = InputBuffer(capacity: capacity, offset: position)
    buffer = target
    transfer = nil
    if position == length {
      target.finish()
      producer = Task { await oldProducer?.value }
    } else {
      producer = Task {
        await oldProducer?.value
        guard !Task.isCancelled else { return }
        await self.pump(buffer: target, revision: token, offset: position)
      }
    }
    lock.unlock()
    oldBuffer.cancel()
    oldProducer?.cancel()
    oldTransfer?.cancel()
    return KirinoSeekResult(status: KIRINO_OK, actual_offset: Int64(position))
  }

  func cancel() {
    lock.lock()
    let opening: CheckedContinuation<InputCapabilities, Error>?
    if case .opening(let continuation) = phase { opening = continuation } else { opening = nil }
    phase = .cancelled
    revision &+= 1
    let target = buffer
    let task = producer
    let transport = transfer
    transfer = nil
    lock.unlock()
    target.cancel()
    task?.cancel()
    transport?.cancel()
    opening?.resume(throwing: InputFailure.cancelled)
  }

  func join() async {
    let task = lock.withLock { producer }
    await task?.value
  }

  private func current(_ token: UInt64) -> Bool { lock.withLock { token == revision } }

  private func publishOpen(_ plan: BodyPlan, response: HTTPURLResponse, token: UInt64) {
    lock.lock()
    var opening: CheckedContinuation<InputCapabilities, Error>?
    if token == revision {
      let range: Range<UInt64>? =
        if case .segment(let start, let end, _) = plan {
          start..<end
        } else { nil }
      validatedResponse = (token, range)
      if case .opening(let continuation) = phase {
        phase = .ready
        opening = continuation
      }
      info = InputCapabilities(
        finite: request.kind == .recording, seekable: plan.range, length: plan.length)
      if validator == nil { validator = HTTPValidator.read(response) }
      representationURL = response.url
    }
    let capabilities = info
    lock.unlock()
    opening?.resume(returning: capabilities)
  }

  private func fail(_ error: Error, buffer: InputBuffer, token: UInt64) {
    let failure = error as? InputFailure ?? .ioError
    lock.lock()
    var opening: CheckedContinuation<InputCapabilities, Error>?
    if token == revision {
      if case .opening(let continuation) = phase { opening = continuation }
      phase = .failed((error as? HTTPOpenFailure)?.platformError)
      info = InputCapabilities(finite: info.finite, seekable: false, length: info.length)
    }
    lock.unlock()
    buffer.finish(failure)
    opening?.resume(throwing: error is HTTPOpenFailure ? error : failure)
  }

  private func pump(buffer: InputBuffer, revision token: UInt64, offset: UInt64) async {
    var attemptOffset = offset
    var lastRecoveryPosition: UInt64?
    do {
      while current(token), !Task.isCancelled {
        let headers: [String: String]
        do { headers = try validatedHTTPHeaders(try await request.headers()) } catch let error
          as InputFailure
        { throw error } catch {
          let native = error as NSError
          throw HTTPOpenFailure(platformError: .nsError(domain: native.domain, code: native.code))
        }
        guard current(token), !Task.isCancelled else { return }
        var urlRequest = URLRequest(url: request.url, timeoutInterval: requestTimeout)
        applyingHTTPHeaders(headers, to: &urlRequest)
        urlRequest.setValue("identity", forHTTPHeaderField: "Accept-Encoding")
        if request.kind == .recording {
          let end = rangeEnd.map(String.init) ?? ""
          urlRequest.setValue("bytes=\(attemptOffset)-\(end)", forHTTPHeaderField: "Range")
          if let validator = lock.withLock({ validator }) {
            urlRequest.setValue(validator.value, forHTTPHeaderField: "If-Range")
          }
        }
        let transfer = HTTPTransfer(
          configuration: configuration, request: urlRequest, buffer: buffer,
          validateResponse: { [self, attemptOffset] response, sentRequest in
            let plan = try validate(
              response, request: sentRequest, offset: attemptOffset, end: rangeEnd)
            guard current(token) else { throw InputFailure.cancelled }
            publishOpen(plan, response: response, token: token)
            return plan.bodyBytes
          }, didReceiveBytes: { [self] count in lock.withLock { fetched += count } })
        let accepted = lock.withLock { () -> Bool in
          guard token == revision, !Task.isCancelled else { return false }
          self.transfer = transfer
          return true
        }
        defer {
          lock.withLock {
            completedTransportBytes += min(
              max(0, transfer.bytesReceived), Int64.max - completedTransportBytes)
            if self.transfer === transfer { self.transfer = nil }
          }
        }
        if !accepted { transfer.cancel() }
        let acceptedBytes: UInt64
        do { acceptedBytes = try await transfer.run() } catch let interruption
          as HTTPTransferInterruption
        {
          guard current(token), !Task.isCancelled else { return }
          let known = capabilities
          let position = buffer.position
          guard request.kind == .recording, rangeEnd == nil, known.seekable,
            let length = known.length, attemptOffset < length,
            interruption.acceptedBytes < length - attemptOffset,
            lastRecoveryPosition.map({ position > $0 }) ?? true
          else { throw InputFailure.ioError }
          attemptOffset += interruption.acceptedBytes
          lastRecoveryPosition = position
          continue
        }
        guard current(token), !Task.isCancelled else { return }
        let known = capabilities
        if request.kind == .recording, known.seekable, let length = known.length {
          let limit = min(rangeEnd.map { $0 + 1 } ?? length, length)
          let (next, overflow) = attemptOffset.addingReportingOverflow(acceptedBytes)
          guard !overflow, next <= limit else { throw InputFailure.ioError }
          if next < limit {
            guard acceptedBytes > 0 else { throw InputFailure.ioError }
            attemptOffset = next
            continue
          }
        }
        buffer.finish(request.kind == .live ? .ioError : nil)
        return
      }
    } catch {
      if current(token) { fail(error, buffer: buffer, token: token) }
    }
  }

  private func validate(
    _ response: HTTPURLResponse, request sentRequest: URLRequest?, offset: UInt64, end: UInt64?
  ) throws
    -> BodyPlan
  {
    // Error responses describe the failed request and may have their own validators.
    if response.statusCode >= 400 && response.statusCode != 416 { throw InputFailure.ioError }
    if let encoding = response.value(forHTTPHeaderField: "Content-Encoding"),
      encoding.lowercased() != "identity"
    {
      throw InputFailure.ioError
    }
    let known = capabilities
    let lengthText = response.value(forHTTPHeaderField: "Content-Length")
    let bodyLength = lengthText.flatMap(UInt64.init)
    if lengthText != nil && (bodyLength == nil || bodyLength! > UInt64(Int64.max)) {
      throw InputFailure.ioError
    }
    let previous = lock.withLock { validator }
    let previousURL = lock.withLock { representationURL }
    if let previous, response.value(forHTTPHeaderField: previous.name) != previous.value {
      // A conditional 206 may omit representation headers under RFC 9110 section 15.3.7.
      guard previous.name == "ETag", previous.value.hasPrefix("\""),
        response.value(forHTTPHeaderField: "ETag") == nil,
        response.statusCode == 206, known.length != nil,
        let previousURL, response.url == previousURL, sentRequest?.url == previousURL,
        sentRequest?.value(forHTTPHeaderField: "Range") != nil,
        sentRequest?.value(forHTTPHeaderField: "If-Range") == previous.value
      else { throw InputFailure.sourceChanged }
    }
    if let previousURL, response.url != previousURL { throw InputFailure.sourceChanged }
    switch response.statusCode {
    case 206:
      if let length = known.length,
        let text = response.value(forHTTPHeaderField: "Content-Range"),
        let total = HTTPContentRange.parse(text)?.total, UInt64(total) != length
      {
        throw InputFailure.sourceChanged
      }
      guard request.kind == .recording,
        let text = response.value(forHTTPHeaderField: "Content-Range"),
        let range = HTTPContentRange.parse(text), let total = range.total, total > 0,
        let first = range.start, let last = range.end,
        UInt64(first) == offset, UInt64(last) <= min(end ?? UInt64(total - 1), UInt64(total - 1)),
        known.length == nil || known.length == UInt64(total),
        bodyLength == nil || bodyLength == UInt64(last - first + 1)
      else { throw InputFailure.ioError }
      return .segment(start: UInt64(first), endExclusive: UInt64(last) + 1, total: UInt64(total))
    case 200, 203:
      if known.seekable || (known.length != nil && known.length != bodyLength) {
        throw InputFailure.sourceChanged
      }
      guard offset == 0, end == nil else { throw InputFailure.ioError }
      return .sequential(length: bodyLength)
    case 416:
      guard request.kind == .recording, let total = known.length, offset == total,
        let text = response.value(forHTTPHeaderField: "Content-Range"),
        let range = HTTPContentRange.parse(text), range.start == nil, range.end == nil,
        range.total.map(UInt64.init) == total
      else { throw InputFailure.ioError }
      return .end(total: total)
    default: throw InputFailure.ioError
    }
  }
}

#if DEBUG
  // Internal adapter; HTTPTransfer remains private. No task is resumed, no I/O.
  final class HTTPPartialAppendTestAdapter: @unchecked Sendable {
    private let buffer: InputBuffer
    private let transfer: HTTPTransfer
    private let delivery = DispatchQueue(label: "kirino.test.scripted-http-delivery")
    init(
      capacity: Int, expectedBytes: UInt64,
      partial: @escaping @Sendable (Int, Int) -> Void,
      cancelledTask: @escaping @Sendable () -> Void
    ) {
      let target = InputBuffer(capacity: capacity)
      target.afterPartialAppendForTesting = partial
      buffer = target
      let responseSize = expectedBytes
      transfer = HTTPTransfer(
        configuration: httpSessionConfiguration(connectionTimeout: 60),
        request: URLRequest(url: URL(string: "http://127.0.0.1/never-started")!), buffer: target,
        validateResponse: { _, _ in responseSize }, didReceiveBytes: { _ in })
      transfer.cancelTaskForTesting = cancelledTask
      transfer.scriptResponseForTesting()
    }
    func deliver(_ bytes: Data, done: @escaping @Sendable () -> Void) {
      delivery.async { [self] in
        transfer.scriptDataForTesting(bytes)
        done()
      }
    }
    func read(_ maximum: Int, whileWaiting: (() -> Void)? = nil) -> InputRead {
      buffer.read(maximum, whileWaiting: whileWaiting)
    }
    func probeExpiredStall() {
      transfer.interruptStalledTransfer(
        after: .seconds(1), now: ContinuousClock.now.advanced(by: .seconds(60)))
    }
    func interruptRead() { buffer.interrupt() }
    func cancel() { transfer.cancel() }
    // Call after delivery completion barrier. Completion itself runs serially.
    func finish() -> (accepted: UInt64?, cancelled: Bool) {
      delivery.sync { transfer.scriptCompletionForTesting() }
    }
    deinit { transfer.stopScriptForTesting() }
  }
  extension HTTPTransfer {
    fileprivate func stopScriptForTesting() {
      task.cancel()
      session.invalidateAndCancel()
    }
    fileprivate func scriptResponseForTesting() {
      let response = HTTPURLResponse(
        url: URL(string: "http://127.0.0.1/never-started")!,
        statusCode: 206, httpVersion: "HTTP/1.1", headerFields: nil)!
      urlSession(session, dataTask: task, didReceive: response) { _ in }
    }
    fileprivate func scriptDataForTesting(_ bytes: Data) {
      urlSession(session, dataTask: task, didReceive: bytes)
    }
    fileprivate func scriptCompletionForTesting() -> (accepted: UInt64?, cancelled: Bool) {
      urlSession(session, task: task, didCompleteWithError: URLError(.cancelled))
      return lock.withLock {
        switch result {
        case .failure(let error as HTTPTransferInterruption): return (error.acceptedBytes, false)
        case .failure(let error as InputFailure): return (nil, error == .cancelled)
        default: return (nil, false)
        }
      }
    }
  }
#endif
