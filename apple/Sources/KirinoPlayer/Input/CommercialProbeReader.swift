// SPDX-License-Identifier: MPL-2.0
import Darwin
import Foundation
import KirinoAppleBridge

/// Reads the byte windows of one commercial walk. A walk owns one reader, and
/// the reader one URLSession, so its probes can reuse a connection. Probe bytes
/// never reach the recording cache. A read blocks; `cancel` ends it.
final class CommercialProbeReader: NSObject, URLSessionDataDelegate, @unchecked Sendable {
  private enum Backing {
    case file(Int32)
    case http(HTTPRequest, URLSession)
  }
  #if DEBUG
    final class Counter: @unchecked Sendable {
      private let lock = NSLock()
      private var count = 0
      func increment() { lock.withLock { count += 1 } }
      var value: Int { lock.withLock { count } }
    }
    static let sessionsOpened = Counter()
    static let httpReadsStarted = Counter()
    static let httpReadsEnded = Counter()
  #endif
  private let length: UInt64
  private var backing: Backing!
  private let lock = NSLock()
  private var cancelled = false
  private var activeTask: URLSessionDataTask?
  private var state: ReadState?

  /// Bytes of one data task, written into the caller's buffer as they arrive.
  private final class ReadState {
    let semaphore = DispatchSemaphore(value: 0)
    let offset: UInt64
    let count: Int
    let out: UnsafeMutablePointer<UInt8>
    var received = 0
    var expected = 0
    var status = KIRINO_OK
    init(offset: UInt64, count: Int, out: UnsafeMutablePointer<UInt8>) {
      self.offset = offset
      self.count = count
      self.out = out
    }
  }

  init?(source: PlaybackSource, length: UInt64) {
    self.length = length
    super.init()
    switch source {
    case .file(let url):
      let descriptor = url.withUnsafeFileSystemRepresentation {
        $0.map { Darwin.open($0, O_RDONLY) } ?? -1
      }
      guard descriptor >= 0 else { return nil }
      backing = .file(descriptor)
    case .http(let request):
      let session = URLSession(
        configuration: httpSessionConfiguration(connectionTimeout: 60),
        delegate: self, delegateQueue: Self.delegateQueue())
      #if DEBUG
        Self.sessionsOpened.increment()
      #endif
      backing = .http(request, session)
    }
  }
  private static func delegateQueue() -> OperationQueue {
    let queue = OperationQueue()
    queue.maxConcurrentOperationCount = 1
    queue.name = "kirino.commercial.probe"
    // Completion releases the user-initiated walk's synchronous read.
    queue.qualityOfService = .userInitiated
    return queue
  }
  deinit {
    if case .file(let descriptor) = backing { Darwin.close(descriptor) }
  }
  /// Ends the walk's session. Call after the walk returns.
  func close() {
    if case .http(_, let session) = backing { session.finishTasksAndInvalidate() }
  }
  func cancel() {
    let task: URLSessionDataTask? = lock.withLock {
      cancelled = true
      return activeTask
    }
    task?.cancel()
  }
  private var isCancelled: Bool { lock.withLock { cancelled } }

  func read(offset: UInt64, count: Int, out: UnsafeMutablePointer<UInt8>, received: inout Int)
    -> KirinoStatus
  {
    guard !isCancelled else { return KIRINO_CANCELLED }
    guard count > 0 else {
      received = 0
      return KIRINO_OK
    }
    switch backing! {
    case .file(let descriptor):
      var info = Darwin.stat()
      guard fstat(descriptor, &info) == 0 else { return KIRINO_IO_ERROR }
      // A file still being written is limited to the length it had at the start.
      guard UInt64(info.st_size) >= length else { return KIRINO_SOURCE_CHANGED }
      guard offset < length else {
        received = 0
        return KIRINO_OK
      }
      let done = pread(
        descriptor, out, min(count, Int(min(UInt64(Int.max), length - offset))), off_t(offset))
      guard done >= 0 else { return KIRINO_IO_ERROR }
      received = done
      return isCancelled ? KIRINO_CANCELLED : KIRINO_OK
    case .http(let request, let session):
      return readHTTP(
        request, session: session, offset: offset, count: count, out: out, received: &received)
    }
  }

  private func headers(_ request: HTTPRequest) -> [String: String]? {
    let semaphore = DispatchSemaphore(value: 0)
    let result = LockedBox<[String: String]?>(nil)
    // A semaphore cannot donate the waiting walk's priority to this task.
    Task.detached(priority: .userInitiated) {
      result.value = try? validatedHTTPHeaders(await request.headers())
      semaphore.signal()
    }
    // Nothing bounds the header provider, so one that never returns holds this
    // read until the walk is cancelled. Cancelling returns here and leaves the
    // refresh to finish on its own.
    while semaphore.wait(timeout: .now() + 0.05) == .timedOut {
      if isCancelled { return nil }
    }
    return result.value
  }

  private func readHTTP(
    _ source: HTTPRequest, session: URLSession, offset: UInt64, count: Int,
    out: UnsafeMutablePointer<UInt8>, received: inout Int
  ) -> KirinoStatus {
    guard let fields = headers(source) else {
      return isCancelled ? KIRINO_CANCELLED : KIRINO_IO_ERROR
    }
    var request = URLRequest(url: source.url)
    applyingHTTPHeaders(fields, to: &request)
    request.setValue("bytes=\(offset)-\(offset + UInt64(count) - 1)", forHTTPHeaderField: "Range")
    request.setValue("identity", forHTTPHeaderField: "Accept-Encoding")
    let read = ReadState(offset: offset, count: count, out: out)
    let task = session.dataTask(with: request)
    let start: Bool = lock.withLock {
      guard !cancelled else { return false }
      activeTask = task
      state = read
      return true
    }
    guard start else { return KIRINO_CANCELLED }
    #if DEBUG
      Self.httpReadsStarted.increment()
      defer { Self.httpReadsEnded.increment() }
    #endif
    task.resume()
    read.semaphore.wait()
    lock.withLock {
      activeTask = nil
      state = nil
    }
    if isCancelled { return KIRINO_CANCELLED }
    if read.status != KIRINO_OK { return read.status }
    received = read.received
    return KIRINO_OK
  }

  private func readState(for task: URLSessionTask) -> ReadState? {
    lock.withLock { task === activeTask ? state : nil }
  }

  func urlSession(
    _ session: URLSession, task: URLSessionTask,
    willPerformHTTPRedirection response: HTTPURLResponse,
    newRequest: URLRequest, completionHandler: @escaping @Sendable (URLRequest?) -> Void
  ) {
    guard let from = response.url, let to = newRequest.url else {
      completionHandler(nil)
      return
    }
    completionHandler(requestForHTTPRedirect(from: from, to: to, request: newRequest))
  }

  func urlSession(
    _ session: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse,
    completionHandler: @escaping @Sendable (URLSession.ResponseDisposition) -> Void
  ) {
    guard let read = readState(for: dataTask) else {
      completionHandler(.cancel)
      return
    }
    guard let http = response as? HTTPURLResponse, http.statusCode == 206,
      let header = http.value(forHTTPHeaderField: "Content-Range"),
      let range = HTTPContentRange.parse(header),
      let total = range.total, let start = range.start, let end = range.end
    else {
      read.status =
        (response as? HTTPURLResponse).flatMap { http -> KirinoStatus? in
          // A 416 reports the current total even without a body range.
          guard http.statusCode == 416,
            let value = http.value(forHTTPHeaderField: "Content-Range"),
            let total = HTTPContentRange.parse(value)?.total
          else { return nil }
          return UInt64(total) != length ? KIRINO_SOURCE_CHANGED : KIRINO_IO_ERROR
        } ?? KIRINO_IO_ERROR
      completionHandler(.cancel)
      return
    }
    guard UInt64(total) == length else {
      read.status = KIRINO_SOURCE_CHANGED
      completionHandler(.cancel)
      return
    }
    guard UInt64(start) == read.offset, end >= start, end - start + 1 <= Int64(read.count) else {
      read.status = KIRINO_IO_ERROR
      completionHandler(.cancel)
      return
    }
    read.expected = Int(end - start + 1)
    completionHandler(.allow)
  }

  func urlSession(_ session: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
    guard let read = readState(for: dataTask), read.status == KIRINO_OK else { return }
    guard read.received + data.count <= read.expected else {
      read.status = KIRINO_IO_ERROR
      dataTask.cancel()
      return
    }
    data.copyBytes(to: read.out.advanced(by: read.received), count: data.count)
    read.received += data.count
  }

  func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
    guard let read = readState(for: task) else { return }
    if read.status == KIRINO_OK, error != nil || read.received < read.expected {
      read.status = KIRINO_IO_ERROR
    }
    read.semaphore.signal()
  }
}

private final class LockedBox<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var stored: Value
  init(_ value: Value) { stored = value }
  var value: Value {
    get { lock.withLock { stored } }
    set { lock.withLock { stored = newValue } }
  }
}

/// The walk's blocking read, off the session actor.
enum CommercialSkipWalk {
  struct Parameters: Sendable {
    var anchors: [Int64]
    var positionUS: Int64
    var positionByte: UInt64
    var bytesPerSecond: Double
    var sourceLength: UInt64
    var serviceID: UInt16
    var audioPID: UInt16
    var effort: KirinoCommercialSearchEffort
    var probeWindowMS: UInt32
  }
  /// A press outside a break finds no end, so walking older silences would only add requests.
  /// The core still uses them as support for an end; zero walks every anchor.
  static func walkedAnchorCount(effort: KirinoCommercialSearchEffort) -> Int {
    effort == KIRINO_COMMERCIAL_SEARCH_ECONOMICAL ? 2 : 0
  }
  static func run(_ parameters: Parameters, reader: CommercialProbeReader) async
    -> KirinoCommercialWalkResult
  {
    await withCheckedContinuation { continuation in
      // `read` blocks; a dispatch thread keeps it off the cooperative pool.
      DispatchQueue.global(qos: .userInitiated).async {
        continuation.resume(returning: perform(parameters, reader: reader))
      }
    }
  }
  private static func perform(_ p: Parameters, reader: CommercialProbeReader)
    -> KirinoCommercialWalkResult
  {
    p.anchors.withUnsafeBufferPointer { anchors in
      var request = KirinoCommercialWalkRequest(
        anchors_us: anchors.baseAddress, anchor_count: anchors.count,
        walked_anchor_count: walkedAnchorCount(effort: p.effort),
        position_us: p.positionUS, position_byte: p.positionByte,
        bytes_per_second: p.bytesPerSecond,
        source_length: p.sourceLength, ts_service_id: p.serviceID, audio_pid: p.audioPID,
        search_effort: p.effort, probe_window_ms: p.probeWindowMS)
      var native = KirinoCommercialReader(
        context: Unmanaged.passUnretained(reader).toOpaque(),
        read: { context, offset, count, out, received in
          let reader = Unmanaged<CommercialProbeReader>.fromOpaque(context!).takeUnretainedValue()
          var done = 0
          let status = reader.read(offset: offset, count: count, out: out!, received: &done)
          received!.pointee = done
          return status
        })
      var result = KirinoCommercialWalkResult()
      let status = kirino_commercial_walk(&request, &native, &result)
      if status != KIRINO_OK {
        result = KirinoCommercialWalkResult()
        result.reason = KIRINO_WALK_READ_FAILED
      }
      return result
    }
  }
}
