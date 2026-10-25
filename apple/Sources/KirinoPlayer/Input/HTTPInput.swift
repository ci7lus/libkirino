// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class HTTPInput: InputDriver, @unchecked Sendable {
  // The producer owns its connection, never this facade. Last source release
  // therefore cancels a producer even while its queue is full.
  private let connection: HTTPConnection
  private let bootstrapLock = NSLock()
  private var bootstrap: HTTPRecordingBootstrap?
  init(
    request: HTTPRequest, capacity: Int = 65536, expected: HTTPIdentityWitness? = nil,
    connectionTimeout: TimeInterval = 60, coalescingReads: Bool = false,
    startOffset: UInt64 = 0, rangeEnd: UInt64? = nil, deferredUntilSeek: Bool = false
  ) {
    connection = HTTPConnection(
      request: request, capacity: capacity, expected: expected,
      connectionTimeout: connectionTimeout, coalescingReads: coalescingReads,
      startOffset: startOffset, rangeEnd: rangeEnd, deferredUntilSeek: deferredUntilSeek)
  }
  var capabilities: InputCapabilities { connection.capabilities }
  var identityWitness: InputWitness { connection.identityWitness }
  var bytesFetched: Int { connection.bytesFetched }
  var transportBytesReceived: Int64 { connection.transportBytesReceived }
  var peakBufferBytes: Int { connection.peakBufferBytes }
  var waitingReaders: Int { connection.waitingReaders }
  var hasValidatedResponse: Bool { connection.hasValidatedResponse }
  func open() async throws -> InputCapabilities { try await connection.open() }
  func installRecordingBootstrap(_ value: HTTPRecordingBootstrap) {
    bootstrapLock.withLock { bootstrap = value }
  }
  var recordingBootstrap: HTTPRecordingBootstrap? { bootstrapLock.withLock { bootstrap } }
  func read(_ maximum: Int) -> InputRead {
    if let bootstrap = bootstrapLock.withLock({ bootstrap }) {
      return bootstrap.readPlayback(maximum)
    }
    return connection.read(maximum)
  }
  func rawRead(_ maximum: Int, coalescing: Bool = false) -> InputRead {
    connection.read(maximum, coalescing: coalescing)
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

private final class HTTPTransfer: NSObject, URLSessionDataDelegate, @unchecked Sendable {
  private let buffer: InputBuffer
  private let validateResponse: @Sendable (HTTPURLResponse) throws -> UInt64?
  private let didReceiveBytes: @Sendable (Int) -> Void
  private let lock = NSLock()
  private var completion: CheckedContinuation<Void, Error>?
  private var result: Result<Void, Error>?
  private var cancelled = false
  private var session: URLSession!
  private var task: URLSessionDataTask!
  private var expectedBytes: UInt64?
  private var responseValidated = false
  private var received: UInt64 = 0
  private var failure: InputFailure?

  init(
    configuration: URLSessionConfiguration, request: URLRequest, buffer: InputBuffer,
    validateResponse: @escaping @Sendable (HTTPURLResponse) throws -> UInt64?,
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

  func run() async throws {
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
    task.cancel()
  }

  func urlSession(
    _ session: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse,
    completionHandler: @escaping @Sendable (URLSession.ResponseDisposition) -> Void
  ) {
    do {
      guard !lock.withLock({ cancelled }) else { throw InputFailure.cancelled }
      guard let response = response as? HTTPURLResponse else { throw InputFailure.ioError }
      expectedBytes = try validateResponse(response)
      responseValidated = true
      completionHandler(.allow)
    } catch {
      failure = error as? InputFailure ?? .ioError
      completionHandler(.cancel)
    }
  }

  func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
    guard failure == nil, !lock.withLock({ cancelled }) else { return }
    dataTask.suspend()
    defer { dataTask.resume() }
    let remaining = min(UInt64(Int64.max), expectedBytes ?? UInt64(Int64.max)) - received
    let accepted = Int(min(UInt64(data.count), remaining))
    if accepted > 0 {
      let bytes = accepted == data.count ? data : Data(data.prefix(accepted))
      guard buffer.appendBlocking(bytes) else {
        dataTask.cancel()
        return
      }
      received += UInt64(accepted)
      didReceiveBytes(accepted)
    }
    if accepted != data.count {
      failure = .ioError
      dataTask.cancel()
    }
  }

  func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
    let outcome: Result<Void, Error>
    if lock.withLock({ cancelled }) {
      outcome = .failure(InputFailure.cancelled)
    } else if let failure {
      outcome = .failure(failure)
    } else if let expectedBytes, received == expectedBytes {
      outcome = .success(())
    } else if responseValidated
      && (error == nil && expectedBytes != nil
        || (error as? URLError).map({ [.networkConnectionLost, .timedOut].contains($0.code) })
          == true)
    {
      outcome = .failure(HTTPTransferInterruption(acceptedBytes: received))
    } else if error != nil {
      outcome = .failure(InputFailure.ioError)
    } else {
      outcome = .success(())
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
    case ready, failed, cancelled
  }
  private struct BodyPlan {
    let length: UInt64?
    let bodyBytes: UInt64?
    let range: Bool
  }
  private let lock = NSLock()
  private let request: HTTPRequest
  private let capacity: Int
  private let coalescingReads: Bool
  private let requestTimeout: TimeInterval
  private let configuration: URLSessionConfiguration
  private let startOffset: UInt64
  private let rangeEnd: UInt64?
  private let deferredUntilSeek: Bool
  private var phase = Phase.idle
  private var buffer: InputBuffer
  private var info: InputCapabilities
  private var revision: UInt64 = 0
  private var validatedRevision: UInt64?
  private var producer: Task<Void, Never>?
  private var transfer: HTTPTransfer?
  private var validator: HTTPValidator?
  private var representationURL: URL?
  private var fetched = 0
  private var peak = 0

  init(
    request: HTTPRequest, capacity: Int, expected: HTTPIdentityWitness?,
    connectionTimeout: TimeInterval, coalescingReads: Bool,
    startOffset: UInt64, rangeEnd: UInt64?, deferredUntilSeek: Bool
  ) {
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
    let configuration = URLSessionConfiguration.ephemeral
    configuration.timeoutIntervalForRequest = requestTimeout
    configuration.timeoutIntervalForResource = max(
      configuration.timeoutIntervalForResource, connectionTimeout)
    configuration.urlCache = nil
    configuration.httpCookieStorage = nil
    configuration.urlCredentialStorage = nil
    configuration.requestCachePolicy = .reloadIgnoringLocalCacheData
    self.configuration = configuration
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
  var transportBytesReceived: Int64 { lock.withLock { transfer?.bytesReceived ?? 0 } }
  var peakBufferBytes: Int { lock.withLock { max(peak, buffer.peakBytes) } }
  var waitingReaders: Int { lock.withLock { buffer.waitingReaders } }
  var hasValidatedResponse: Bool {
    lock.withLock {
      guard case .ready = phase else { return false }
      return validatedRevision == revision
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

  func read(_ maximum: Int, coalescing: Bool? = nil) -> InputRead {
    lock.withLock { buffer }.read(maximum, minimum: (coalescing ?? coalescingReads) ? capacity : 1)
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
      validatedRevision = token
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

  private func fail(_ error: InputFailure, buffer: InputBuffer, token: UInt64) {
    lock.lock()
    var opening: CheckedContinuation<InputCapabilities, Error>?
    if token == revision {
      if case .opening(let continuation) = phase { opening = continuation }
      phase = .failed
      info = InputCapabilities(finite: info.finite, seekable: false, length: info.length)
    }
    lock.unlock()
    buffer.finish(error)
    opening?.resume(throwing: error)
  }

  private func pump(buffer: InputBuffer, revision token: UInt64, offset: UInt64) async {
    var attemptOffset = offset
    var lastRecoveryPosition: UInt64?
    do {
      while current(token), !Task.isCancelled {
        let headers: [String: String]
        do { headers = try validatedHTTPHeaders(try await request.headers()) } catch let error
          as InputFailure
        { throw error } catch { throw InputFailure.ioError }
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
          validateResponse: { [self, attemptOffset] response in
            let plan = try validate(response, offset: attemptOffset, end: rangeEnd)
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
          lock.withLock { if self.transfer === transfer { self.transfer = nil } }
        }
        if !accepted { transfer.cancel() }
        do { try await transfer.run() } catch let interruption as HTTPTransferInterruption {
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
        buffer.finish(request.kind == .live ? .ioError : nil)
        return
      }
    } catch {
      if current(token) { fail(error as? InputFailure ?? .ioError, buffer: buffer, token: token) }
    }
  }

  private func validate(_ response: HTTPURLResponse, offset: UInt64, end: UInt64?) throws
    -> BodyPlan
  {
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
      throw InputFailure.sourceChanged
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
        UInt64(first) == offset, UInt64(last) == min(end ?? UInt64(total - 1), UInt64(total - 1)),
        known.length == nil || known.length == UInt64(total),
        bodyLength == nil || bodyLength == UInt64(last - first + 1)
      else { throw InputFailure.ioError }
      return BodyPlan(
        length: UInt64(total), bodyBytes: UInt64(last - first + 1), range: true)
    case 200:
      if known.seekable || (known.length != nil && known.length != bodyLength) {
        throw InputFailure.sourceChanged
      }
      guard offset == 0, end == nil else { throw InputFailure.ioError }
      return BodyPlan(length: bodyLength, bodyBytes: bodyLength, range: false)
    case 416:
      guard request.kind == .recording, let total = known.length, offset == total,
        let text = response.value(forHTTPHeaderField: "Content-Range"),
        let range = HTTPContentRange.parse(text), range.start == nil, range.end == nil,
        range.total.map(UInt64.init) == total
      else { throw InputFailure.ioError }
      return BodyPlan(length: total, bodyBytes: 0, range: true)
    default: throw InputFailure.ioError
    }
  }
}
