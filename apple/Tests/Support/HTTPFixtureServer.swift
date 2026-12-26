// SPDX-License-Identifier: MPL-2.0
import Foundation
import Network

final class HTTPFixtureServer: @unchecked Sendable {
  enum Mode: Sendable {
    case range, rangeTruncated, disconnectBeforeHeaders, unauthorized, originTimeout, changed,
      ignored, truncated, delayed, headersOnly, wrongRange,
      unsatisfied, live, redirect, rangeDelayed, rangeOpenDelayed, reopenChanged, reopenLength,
      reopenIgnored, reopenRedirect, noValidator, persistent, persistentDelayed, shortRange,
      overlongRange, nonAuthoritative, rangePastEnd, rangeLengthMismatch, sameOriginRedirect,
      conditionalRange
  }
  let body: Data
  private let reconnectBody: Data?
  private let mode: Mode
  private let reopenMode: Mode?
  private let responseModes: [Int: Mode]
  private let validatorHeaders: [Int: String]
  private let redirect: URL?
  private let initialBytes: Int
  private let maximumRangeBytes: Int?
  private let stallRange: Range<Int>?
  private let listener: NWListener
  private let queue = DispatchQueue(label: "kirino.http.fixture")
  private let lock = NSLock()
  private var connections: [NWConnection] = []
  private var closedByPeer = 0
  var activeConnections: Int { lock.withLock { connections.count } }
  var peerCloseCount: Int { lock.withLock { closedByPeer } }
  private var requestHeaders: [String] = []
  private var modeOverride: (range: ClosedRange<Int>, mode: Mode)?
  /// Requests whose 1-based index is within `index...last` use `mode`, or
  /// return to the fixed modes when nil. Replaces an earlier override.
  func setResponseMode(fromIndex index: Int, through last: Int = .max, _ mode: Mode?) {
    lock.withLock { modeOverride = mode.map { (index...last, $0) } }
  }
  private var completedBodyBytes: [Int: Int] = [:]
  var bodyBytesSentByRequest: [Int: Int] { lock.withLock { completedBodyBytes } }
  private var delayedBodies: [(NWConnection, Data)] = []
  private var releasedBodies = false
  var onRequest: (@Sendable () -> Void)?
  private(set) var port: UInt16 = 0

  init(
    _ mode: Mode, size: Int = 512 * 1024, redirect: URL? = nil, body: Data? = nil,
    initialBytes: Int = 4096, stallRange: Range<Int>? = nil, reconnectBody: Data? = nil,
    reopenMode: Mode? = nil, responseModes: [Int: Mode] = [:], maximumRangeBytes: Int? = nil,
    validatorHeaders: [Int: String] = [:]
  ) throws {
    self.reconnectBody = reconnectBody
    self.mode = mode
    self.reopenMode = reopenMode
    self.responseModes = responseModes
    self.validatorHeaders = validatorHeaders
    self.redirect = redirect
    self.initialBytes = initialBytes
    self.maximumRangeBytes = maximumRangeBytes
    self.stallRange = stallRange
    self.body = body ?? Data((0..<size).map { UInt8($0 % 251) })
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
    listener = try NWListener(using: parameters)
    let ready = DispatchSemaphore(value: 0)
    listener.stateUpdateHandler = { state in
      if case .ready = state { ready.signal() }
      if case .failed = state { ready.signal() }
    }
    listener.newConnectionHandler = { [weak self] connection in
      guard let self else {
        connection.cancel()
        return
      }
      self.lock.withLock { self.connections.append(connection) }
      connection.start(queue: self.queue)
      self.receive(connection, data: Data())
    }
    listener.start(queue: queue)
    guard ready.wait(timeout: .now() + 3) == .success, let port = listener.port else {
      throw URLError(.cannotConnectToHost)
    }
    self.port = port.rawValue
  }

  var url: URL { URL(string: "http://127.0.0.1:\(port)/fixture")! }
  var requests: [String] { lock.withLock { requestHeaders } }
  func releaseDelayedBodies() {
    let pending = lock.withLock {
      releasedBodies = true
      let pending = delayedBodies
      delayedBodies.removeAll()
      return pending
    }
    for (connection, body) in pending {
      let keepOpen = mode == .persistentDelayed
      queue.async {
        connection.send(
          content: body,
          completion: .contentProcessed { _ in
            if keepOpen { return }
            connection.send(
              content: nil, contentContext: .finalMessage, isComplete: true,
              completion: .contentProcessed { _ in connection.cancel() })
          })
      }
    }
  }
  func sendLive(_ data: Data) {
    let peers = lock.withLock { connections }
    queue.async {
      for connection in peers {
        connection.send(content: data, completion: .contentProcessed { _ in })
      }
    }
  }
  func disconnect() {
    lock.withLock {
      for connection in connections { connection.cancel() }
      connections.removeAll()
      delayedBodies.removeAll()
    }
  }
  func stop() {
    listener.cancel()
    disconnect()
  }
  deinit { stop() }

  private func receive(_ connection: NWConnection, data: Data) {
    connection.receive(minimumIncompleteLength: 1, maximumLength: 8192) {
      [weak self] chunk, _, done, error in
      guard let self else { return }
      var received = data
      if let chunk { received.append(chunk) }
      if let text = String(data: received, encoding: .utf8), text.contains("\r\n\r\n") {
        self.lock.withLock { self.requestHeaders.append(text) }
        self.respond(connection, request: text)
        self.watchPeerClose(connection)
        self.onRequest?()
      } else if !done && error == nil && received.count < 16384 {
        self.receive(connection, data: received)
      } else {
        // A cancelled request can close its connection before sending anything.
        self.forget(connection)
        connection.cancel()
      }
    }
  }

  private func respond(_ connection: NWConnection, request: String) {
    let mode = lock.withLock {
      if let modeOverride, modeOverride.range.contains(requestHeaders.count) {
        return modeOverride.mode
      }
      return responseModes[requestHeaders.count]
        ?? (requestHeaders.count > 1 ? (reopenMode ?? self.mode) : self.mode)
    }
    if mode == .disconnectBeforeHeaders {
      connection.cancel()
      return
    }
    if mode == .originTimeout {
      send(
        connection,
        header:
          "HTTP/1.1 522 Connection Timed Out\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        data: Data())
      return
    }
    if mode == .unauthorized {
      send(
        connection,
        header:
          "HTTP/1.1 401 Unauthorized\r\nETag: \"fixture-v1\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        data: Data())
      return
    }
    let body = lock.withLock {
      requestHeaders.count > 1 ? (reconnectBody ?? self.body) : self.body
    }
    if mode == .persistentDelayed {
      let prefix = body.prefix(initialBytes)
      lock.withLock { delayedBodies.append((connection, Data(body.dropFirst(prefix.count)))) }
      connection.send(
        content: Data("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n".utf8) + prefix,
        completion: .contentProcessed { _ in })
      return
    }
    if mode == .persistent {
      connection.send(
        content: Data("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n".utf8) + body,
        completion: .contentProcessed { _ in })
      return
    }
    if mode == .sameOriginRedirect {
      send(
        connection,
        header:
          "HTTP/1.1 302 Found\r\nLocation: /relocated\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        data: Data())
      return
    }
    if mode == .redirect || (mode == .reopenRedirect && lock.withLock { requestHeaders.count > 1 }),
      let redirect
    {
      send(
        connection,
        header:
          "HTTP/1.1 302 Found\r\nLocation: \(redirect.absoluteString)\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        data: Data())
      return
    }
    let rangeLine = request.components(separatedBy: "\r\n").first {
      $0.lowercased().hasPrefix("range:")
    }
    let bounds = rangeLine?.components(separatedBy: "=").last?.components(separatedBy: "-")
    let start = bounds?.first.flatMap { Int($0) } ?? 0
    let segmentLimit = maximumRangeBytes ?? (mode == .shortRange ? 8192 : nil)
    let requestedEnd = bounds?.last.flatMap { Int($0) } ?? (body.count - 1)
    let end = min(
      mode == .rangePastEnd ? requestedEnd + 1 : requestedEnd,
      body.count - 1, segmentLimit.map { start + $0 - 1 } ?? Int.max)
    let reopened = lock.withLock { requestHeaders.count > 1 }
    let matchesIfRange = request.components(separatedBy: "\r\n").contains {
      $0.lowercased() == "if-range: \"fixture-v1\""
    }
    let supportsRange =
      mode == .range || mode == .rangeTruncated || mode == .changed || mode == .wrongRange
      || mode == .rangeDelayed || mode == .rangeOpenDelayed
      || mode == .reopenChanged || mode == .reopenLength || mode == .noValidator
      || mode == .reopenRedirect
      || mode == .shortRange || mode == .overlongRange || mode == .rangePastEnd
      || mode == .rangeLengthMismatch
      || (mode == .conditionalRange && matchesIfRange)
      || (mode == .reopenIgnored && !reopened)
    if mode == .unsatisfied || (supportsRange && start >= body.count) {
      send(
        connection,
        header:
          "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */\(body.count)\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        data: Data())
      return
    }
    let partial = supportsRange
    let payload = partial ? body.subdata(in: start..<(end + 1)) : body
    let responseStart = mode == .wrongRange ? start + 1 : start
    let total = body.count + (mode == .reopenLength && reopened ? 1 : 0)
    let contentRange =
      partial ? "Content-Range: bytes \(responseStart)-\(end)/\(total)\r\n" : ""
    let etag =
      (mode == .changed && start > 0) || (mode == .reopenChanged && reopened)
      ? "fixture-v2" : "fixture-v1"
    let validator =
      lock.withLock { validatorHeaders[requestHeaders.count] }
      ?? (mode == .noValidator || mode == .reopenRedirect || mode == .conditionalRange
        ? "" : "ETag: \"\(etag)\"\r\n")
    let contentLength =
      mode == .overlongRange || mode == .rangeTruncated
      ? "" : "Content-Length: \(payload.count + (mode == .rangeLengthMismatch ? 1 : 0))\r\n"
    let header =
      "HTTP/1.1 \(partial ? "206 Partial Content" : (mode == .nonAuthoritative ? "203 Non-Authoritative Information" : "200 OK"))\r\n\(contentRange)\(contentLength)\(validator)Connection: close\r\n\r\n"
    if mode == .rangeOpenDelayed {
      lock.withLock { delayedBodies.append((connection, Data(header.utf8) + payload)) }
      return
    }
    let delayedRange = mode == .rangeDelayed && (stallRange?.overlaps(start..<(end + 1)) ?? true)
    let prefixCount =
      delayedRange
      ? max(initialBytes, (stallRange?.lowerBound ?? start) - start + initialBytes) : initialBytes
    let prefix = mode == .headersOnly ? Data() : payload.prefix(prefixCount)
    let delay =
      (mode == .delayed || delayedRange)
      && lock.withLock {
        guard !releasedBodies else { return false }
        delayedBodies.append((connection, Data(payload.dropFirst(prefix.count))))
        return true
      }
    if mode == .rangeTruncated {
      send(connection, header: header, data: Data(prefix))
    } else if delay || mode == .truncated || mode == .headersOnly {
      connection.send(
        content: Data(header.utf8) + prefix, completion: .contentProcessed { _ in })
    } else {
      send(connection, header: header, data: mode == .overlongRange ? payload + Data([0]) : payload)
    }
  }

  private func send(_ connection: NWConnection, header: String, data: Data) {
    let requestIndex = lock.withLock { requestHeaders.count }
    connection.send(
      content: Data(header.utf8) + data,
      completion: .contentProcessed { [weak self] error in
        if error == nil, let self {
          self.lock.withLock { self.completedBodyBytes[requestIndex, default: 0] += data.count }
        }
        connection.send(
          content: nil, contentContext: .finalMessage, isComplete: true,
          completion: .contentProcessed { _ in connection.cancel() }
        )
      })
  }
  private func watchPeerClose(_ connection: NWConnection) {
    connection.receive(minimumIncompleteLength: 1, maximumLength: 8192) {
      [weak self] _, _, done, error in
      guard let self else { return }
      if done || error != nil {
        if self.forget(connection) { self.lock.withLock { self.closedByPeer += 1 } }
        connection.cancel()
      } else {
        self.watchPeerClose(connection)
      }
    }
  }

  @discardableResult private func forget(_ connection: NWConnection) -> Bool {
    lock.withLock {
      guard let index = connections.firstIndex(where: { $0 === connection }) else { return false }
      connections.remove(at: index)
      return true
    }
  }
}
