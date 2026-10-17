// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

protocol MediaWorking: AnyObject, Sendable {
  var events: WorkerEvents { get }
  func start(source: PlaybackSource, serviceID: UInt16?, generation: UInt64)
  func cancel()
  func join() async
}

final class MediaWorker: MediaWorking, @unchecked Sendable {
  let events = WorkerEvents()
  private let lock = NSLock()
  private let queue = DispatchQueue(label: "org.libkirino.media-worker")
  private let limits: PlaybackLimits
  private var input: (any InputDriver)?
  private var task: Task<Void, Never>?
  private var cancelled = false
  init(limits: PlaybackLimits = PlaybackLimits()) { self.limits = limits }
  private var isCancelled: Bool { lock.withLock { cancelled } }

  func start(source: PlaybackSource, serviceID: UInt16?, generation: UInt64) {
    lock.lock()
    guard task == nil, !cancelled else {
      lock.unlock()
      return
    }
    let driver: any InputDriver
    switch source {
    case .file(let url): driver = FileInput(url: url)
    case .http(let request): driver = HTTPInput(request: request)
    }
    input = driver
    task = Task {
      let opened: Result<InputCapabilities, Error>
      do { opened = .success(try await driver.open()) } catch { opened = .failure(error) }
      await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
        queue.async { [self] in
          defer {
            events.cancel()
            continuation.resume()
          }
          guard !isCancelled else { return }
          switch opened {
          case .success(let capabilities):
            run(
              driver: driver, capabilities: capabilities, serviceID: serviceID,
              generation: generation)
          case .failure(let error):
            let failure: PlaybackFailure =
              (error as? InputFailure) == .cancelled
              ? .cancelled : .failed(code: Int32(KIRINO_IO_ERROR.rawValue))
            _ = events.send(.failed(failure, generation: generation))
          }
        }
      }
    }
    lock.unlock()
  }

  func cancel() {
    lock.lock()
    cancelled = true
    let driver = input
    let task = task
    lock.unlock()
    driver?.cancel()
    events.cancel()
    task?.cancel()
  }
  func join() async { await lock.withLock { task }?.value }
  deinit { cancel() }

  private func run(
    driver: any InputDriver, capabilities: InputCapabilities, serviceID: UInt16?, generation: UInt64
  ) {
    do {
      let native = try NativeInput(driver)
      var source = native.source
      var demuxConfig = KirinoDemuxConfig()
      demuxConfig.service_id = serviceID ?? 0
      var decodeConfig = KirinoDecodeConfig()
      decodeConfig.video_path = KIRINO_DECODE_PREFER_HARDWARE
      decodeConfig.max_frame_bytes = limits.maxMediaBytes
      var worker: OpaquePointer?
      let opened = kirino_apple_worker_open(&source, &demuxConfig, &decodeConfig, &worker)
      guard opened == KIRINO_OK, let worker else {
        if !isCancelled {
          _ = events.send(
            .failed(failure(opened, requestedService: serviceID), generation: generation))
        }
        return
      }
      defer {
        kirino_apple_worker_destroy(worker)
        withExtendedLifetime(native) {}
      }
      guard let catalog = kirino_apple_worker_catalog(worker) else { throw InputFailure.ioError }
      let summary = copyCatalog(catalog, capabilities: capabilities)
      kirino_catalog_release(catalog)
      guard events.send(.catalog(summary, generation: generation)) else { return }
      while !isCancelled {
        var raw: OpaquePointer?
        let status = kirino_apple_worker_next(worker, &raw)
        if status == KIRINO_AGAIN { continue }
        if status == KIRINO_OK, let raw {
          let media: OwnedMedia? = autoreleasepool {
            defer { kirino_apple_media_release(raw) }
            guard let sample = kirino_apple_media_sample(raw),
              let view = kirino_apple_media_view(raw)?.pointee
            else { return nil }
            return OwnedMedia(
              sample: sample, kind: view.kind == KIRINO_MEDIA_VIDEO ? .video : .audio,
              trackID: view.track_id, nativeEpoch: view.epoch, formatID: view.format_id,
              bytes: view.byte_count)
          }
          guard let media else { throw InputFailure.ioError }
          guard events.send(.media(media, generation: generation)) else { return }
        } else if status == KIRINO_INVALID_DATA {
          guard
            events.send(
              .diagnostic(
                PlaybackDiagnostic(
                  code: Int32(status.rawValue), recoverable: true, limitReached: false),
                generation: generation))
          else { return }
        } else {
          if status == KIRINO_END {
            _ = events.send(.ended(generation: generation))
          } else if !isCancelled {
            _ = events.send(.failed(failure(status), generation: generation))
          }
          return
        }
      }
    } catch {
      if !isCancelled {
        _ = events.send(
          .failed(.failed(code: Int32(KIRINO_IO_ERROR.rawValue)), generation: generation))
      }
    }
  }

  private func failure(_ status: KirinoStatus, requestedService: UInt16? = nil) -> PlaybackFailure {
    switch status {
    case KIRINO_CANCELLED: .cancelled
    case KIRINO_UNSUPPORTED: requestedService == nil ? .unsupported : .unavailableService
    case KIRINO_LIMIT: .limit
    default: .failed(code: Int32(status.rawValue))
    }
  }

  private func copyCatalog(_ catalog: OpaquePointer, capabilities: InputCapabilities)
    -> PlaybackCatalog
  {
    let view = kirino_catalog_view(catalog)!.pointee
    let tracks = UnsafeBufferPointer(start: view.tracks, count: view.track_count).compactMap {
      track -> PlaybackTrack? in
      let kind: PlaybackTrack.Kind
      switch track.kind {
      case KIRINO_MEDIA_VIDEO: kind = .video
      case KIRINO_MEDIA_AUDIO: kind = .audio
      case KIRINO_MEDIA_CAPTION: kind = .caption
      default: return nil
      }
      let codec: PlaybackTrack.Codec
      switch track.codec {
      case KIRINO_CODEC_MPEG2VIDEO: codec = .mpeg2
      case KIRINO_CODEC_H264: codec = .h264
      case KIRINO_CODEC_AAC: codec = .aac
      case KIRINO_CODEC_ARIB_CAPTION: codec = .b24
      default: codec = .unknown
      }
      return PlaybackTrack(id: track.track_id, kind: kind, codec: codec)
    }
    return PlaybackCatalog(
      serviceID: view.selected_service_id, tracks: tracks, finite: capabilities.finite,
      seekable: capabilities.seekable, length: capabilities.length)
  }
}

final class PlaybackIntent: @unchecked Sendable {
  private let lock = NSLock()
  private var desired: Double = 0
  var rate: Double { lock.withLock { desired } }
  func update(rate: Double) { lock.withLock { desired = rate } }
}

final class WorkerEvents: AsyncSequence, @unchecked Sendable {
  typealias Element = WorkerEvent
  struct AsyncIterator: AsyncIteratorProtocol {
    let channel: WorkerEvents
    mutating func next() async -> WorkerEvent? { await channel.next() }
  }
  func makeAsyncIterator() -> AsyncIterator { AsyncIterator(channel: self) }
  private let condition = NSCondition()
  private var pending: WorkerEvent?
  private var delivered = false
  private var receiver: CheckedContinuation<WorkerEvent?, Never>?
  private var closed = false

  // Acknowledgment, rather than next(), releases the dedicated producer.
  func send(_ event: WorkerEvent) -> Bool {
    condition.lock()
    while pending != nil && !closed { condition.wait() }
    guard !closed else {
      condition.unlock()
      return false
    }
    pending = event
    let waiting = receiver
    receiver = nil
    delivered = waiting != nil
    condition.unlock()
    waiting?.resume(returning: event)
    condition.lock()
    while pending != nil && !closed { condition.wait() }
    let accepted = !closed
    condition.unlock()
    return accepted
  }

  private func next() async -> WorkerEvent? {
    await withCheckedContinuation { continuation in
      condition.lock()
      if closed {
        condition.unlock()
        continuation.resume(returning: nil)
        return
      }
      if let pending, !delivered {
        delivered = true
        condition.unlock()
        continuation.resume(returning: pending)
      } else {
        precondition(receiver == nil)
        receiver = continuation
        condition.unlock()
      }
    }
  }
  func acknowledge() {
    condition.withLock {
      pending = nil
      delivered = false
      condition.broadcast()
    }
  }
  func cancel() {
    condition.lock()
    closed = true
    pending = nil
    let waiting = receiver
    receiver = nil
    condition.broadcast()
    condition.unlock()
    waiting?.resume(returning: nil)
  }
}

final class PlaybackWake: @unchecked Sendable {
  private let lock = NSLock()
  private var revision: UInt64 = 0
  private var waiters: [CheckedContinuation<Void, Never>] = []
  var stamp: UInt64 { lock.withLock { revision } }
  func wait(after stamp: UInt64) async {
    await withCheckedContinuation { continuation in
      lock.lock()
      if stamp != revision {
        lock.unlock()
        continuation.resume()
      } else {
        waiters.append(continuation)
        lock.unlock()
      }
    }
  }
  func signal() {
    lock.lock()
    revision &+= 1
    let ready = waiters
    waiters.removeAll()
    lock.unlock()
    for waiter in ready { waiter.resume() }
  }
}
