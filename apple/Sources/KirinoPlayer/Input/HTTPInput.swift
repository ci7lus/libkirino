// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class HTTPInput: InputDriver, @unchecked Sendable {
  // The producer owns its connection, never this facade. Last source release
  // therefore cancels a producer even while its queue is full.
  private let connection: HTTPConnection
  init(
    request: HTTPRequest, capacity: Int = 65536, expected: HTTPIdentityWitness? = nil,
    connectionTimeout: TimeInterval = 60
  ) {
    connection = HTTPConnection(
      request: request, capacity: capacity, expected: expected, connectionTimeout: connectionTimeout
    )
  }
  var capabilities: InputCapabilities { connection.capabilities }
  var identityWitness: InputWitness { connection.identityWitness }
  var bytesFetched: Int { connection.bytesFetched }
  var peakBufferBytes: Int { connection.peakBufferBytes }
  var waitingReaders: Int { connection.waitingReaders }
  func open() async throws -> InputCapabilities { try await connection.open() }
  func read(_ maximum: Int) -> InputRead { connection.read(maximum) }
  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    connection.seek(offset, whence: whence)
  }
  func cancel() { connection.cancel() }
  func interrupt() { connection.interrupt() }
  func join() async { await connection.join() }
  deinit { connection.cancel() }
}

private final class HTTPRedirectDelegate: NSObject, URLSessionDataDelegate {
  func urlSession(_ session: URLSession, didCreateTask task: URLSessionTask) {
    (task as? URLSessionDataTask)?.prefersIncrementalDelivery = true
  }

  func urlSession(
    _ session: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse,
    completionHandler: @escaping @Sendable (URLSession.ResponseDisposition) -> Void
  ) {
    completionHandler(.allow)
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
    let eof: Bool
  }
  private let lock = NSLock()
  private let request: HTTPRequest
  private let capacity: Int
  private let requestTimeout: TimeInterval
  private let session: URLSession
  private let delegate = HTTPRedirectDelegate()
  private var phase = Phase.idle
  private var buffer: InputBuffer
  private var info: InputCapabilities
  private var revision: UInt64 = 0
  private var producer: Task<Void, Never>?
  private var networkTask: URLSessionTask?
  private var validator: HTTPValidator?
  private var representationURL: URL?
  private var fetched = 0
  private var peak = 0
  private static let rangeBytes: UInt64 = 65536
  private static let batchBytes = 4096

  init(
    request: HTTPRequest, capacity: Int, expected: HTTPIdentityWitness?,
    connectionTimeout: TimeInterval
  ) {
    precondition(capacity > 0)
    // Short setup budgets expire through the session deadline and report .limit.
    requestTimeout = max(60, connectionTimeout)
    self.request = request
    self.capacity = capacity
    buffer = InputBuffer(capacity: capacity)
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
    session = URLSession(configuration: configuration)
  }

  // A cancelled producer can still be entering URLSession.bytes. Its retained
  // connection keeps the session valid until that request has been cancelled.
  deinit { session.invalidateAndCancel() }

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
  var peakBufferBytes: Int { lock.withLock { max(peak, buffer.peakBytes) } }
  var waitingReaders: Int { lock.withLock { buffer.waitingReaders } }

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
          phase = .opening(continuation)
          let target = buffer
          let token = revision
          producer = Task { await self.pump(buffer: target, revision: token, offset: 0) }
          lock.unlock()
        }
      }, onCancel: { self.cancel() })
  }

  func read(_ maximum: Int) -> InputRead {
    lock.withLock { buffer }.read(maximum)
  }
  func interrupt() { lock.withLock { buffer }.interrupt() }

  func seek(_ offset: Int64, whence: KirinoSeekWhence) -> KirinoSeekResult {
    lock.lock()
    if case .cancelled = phase {
      lock.unlock()
      return KirinoSeekResult(status: KIRINO_CANCELLED, actual_offset: -1)
    }
    guard case .ready = phase, info.seekable, let length = info.length else {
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
    let oldTask = networkTask
    peak = max(peak, oldBuffer.peakBytes)
    revision &+= 1
    let token = revision
    let target = InputBuffer(capacity: capacity, offset: position)
    buffer = target
    networkTask = nil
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
    oldTask?.cancel()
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
    let transport = networkTask
    networkTask = nil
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
    var position = offset
    var pending = Data()
    do {
      while current(token), await buffer.waitForSpace() {
        let headers: [String: String]
        do { headers = try validatedHTTPHeaders(try await request.headers()) } catch let
          error
          as InputFailure
        { throw error } catch { throw InputFailure.ioError }
        guard current(token), !Task.isCancelled else { return }
        var urlRequest = URLRequest(url: request.url, timeoutInterval: requestTimeout)
        applyingHTTPHeaders(headers, to: &urlRequest)
        urlRequest.setValue("identity", forHTTPHeaderField: "Accept-Encoding")
        let end = min(UInt64(Int64.max), position + Self.rangeBytes - 1)
        if request.kind == .recording {
          urlRequest.setValue("bytes=\(position)-\(end)", forHTTPHeaderField: "Range")
          if let validator = lock.withLock({ validator }) {
            urlRequest.setValue(validator.value, forHTTPHeaderField: "If-Range")
          }
        }
        let (bytes, response) = try await session.bytes(for: urlRequest, delegate: delegate)
        let accepted = lock.withLock { () -> Bool in
          guard token == self.revision else { return false }
          networkTask = bytes.task
          return true
        }
        guard accepted else {
          bytes.task.cancel()
          return
        }
        guard let response = response as? HTTPURLResponse else {
          throw InputFailure.ioError
        }
        let plan = try validate(response, offset: position, end: end)
        publishOpen(plan, response: response, token: token)
        if plan.eof {
          bytes.task.cancel()
          buffer.finish()
          return
        }
        var received: UInt64 = 0
        var iterator = bytes.makeAsyncIterator()
        pending.removeAll(keepingCapacity: true)
        while let byte = try await iterator.next() {
          guard current(token), !Task.isCancelled else { return }
          received += 1
          guard received <= UInt64(Int64.max),
            plan.bodyBytes.map({ received <= $0 }) ?? true
          else {
            throw InputFailure.ioError
          }
          pending.append(byte)
          if pending.count == min(Self.batchBytes, capacity) {
            lock.withLock { fetched += pending.count }
            guard await buffer.append(pending) else { return }
            pending.removeAll(keepingCapacity: true)
          }
        }
        if !pending.isEmpty {
          lock.withLock { fetched += pending.count }
          guard await buffer.append(pending) else { return }
          pending.removeAll(keepingCapacity: true)
        }
        guard plan.bodyBytes.map({ received == $0 }) ?? true else {
          throw InputFailure.ioError
        }
        position += received
        if !plan.range || position == plan.length {
          buffer.finish(request.kind == .live ? .ioError : nil)
          return
        }
      }
    } catch {
      if current(token) {
        if !pending.isEmpty {
          lock.withLock { fetched += pending.count }
          _ = await buffer.append(pending)
        }
        fail(error as? InputFailure ?? .ioError, buffer: buffer, token: token)
      }
    }
  }

  private func validate(_ response: HTTPURLResponse, offset: UInt64, end: UInt64) throws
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
        UInt64(first) == offset, UInt64(last) == min(end, UInt64(total - 1)),
        known.length == nil || known.length == UInt64(total),
        bodyLength == nil || bodyLength == UInt64(last - first + 1)
      else { throw InputFailure.ioError }
      return BodyPlan(
        length: UInt64(total), bodyBytes: UInt64(last - first + 1), range: true, eof: false)
    case 200:
      if known.seekable || (known.length != nil && known.length != bodyLength) {
        throw InputFailure.sourceChanged
      }
      guard offset == 0 else { throw InputFailure.ioError }
      return BodyPlan(length: bodyLength, bodyBytes: bodyLength, range: false, eof: false)
    case 416:
      guard request.kind == .recording, let total = known.length, offset == total,
        let text = response.value(forHTTPHeaderField: "Content-Range"),
        let range = HTTPContentRange.parse(text), range.start == nil, range.end == nil,
        range.total.map(UInt64.init) == total
      else { throw InputFailure.ioError }
      return BodyPlan(length: total, bodyBytes: 0, range: true, eof: true)
    default: throw InputFailure.ioError
    }
  }
}
