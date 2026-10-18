// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

protocol MediaWorking: AnyObject, Sendable {
  var events: WorkerEvents { get }
  func start(
    source: PreparedSource, purpose: OpenPurpose, serviceID: UInt16?, generation: UInt64,
    seekTo: PlaybackTime?)
  func cancel()
  func join() async
  func selectAudio(_ command: AudioSelectionCommand)
}

extension PlaybackFailure {
  var diagnostic: PlaybackDiagnostic {
    let code: KirinoStatus
    switch self {
    case .cancelled: code = KIRINO_CANCELLED
    case .unsupported, .unavailableService: code = KIRINO_UNSUPPORTED
    case .limit: code = KIRINO_LIMIT
    case .invalidState, .invalidValue: code = KIRINO_INVALID_DATA
    case .sourceChanged: code = KIRINO_SOURCE_CHANGED
    case .failed(let value):
      return PlaybackDiagnostic(code: value, recoverable: false, limitReached: false)
    }
    return PlaybackDiagnostic(
      code: Int32(code.rawValue), recoverable: false, limitReached: self == .limit)
  }
}

final class MediaWorker: MediaWorking, @unchecked Sendable {
  let events = WorkerEvents()
  private let lock = NSLock()
  private let queue = DispatchQueue(label: "org.libkirino.media-worker")
  private let limits: PlaybackLimits
  private var input: (any InputDriver)?
  private var task: Task<Void, Never>?
  private var cancelled = false
  private var audioSelection: AudioSelectionCommand?
  init(limits: PlaybackLimits = PlaybackLimits()) { self.limits = limits }
  private var isCancelled: Bool { lock.withLock { cancelled } }
  var waitingReaders: Int { (lock.withLock { input } as? HTTPInput)?.waitingReaders ?? 0 }
  func selectAudio(_ command: AudioSelectionCommand) {
    lock.withLock { audioSelection = command }
  }

  func start(
    source: PreparedSource, purpose: OpenPurpose, serviceID: UInt16?, generation: UInt64,
    seekTo: PlaybackTime? = nil
  ) {
    lock.lock()
    guard task == nil, !cancelled else {
      lock.unlock()
      return
    }
    task = Task {
      let opened: Result<OpenedInput, Error>
      do { opened = .success(try await source.open(purpose: purpose)) } catch {
        opened = .failure(error)
      }
      await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
        queue.async { [self] in
          defer {
            events.cancel()
            continuation.resume()
          }
          switch opened {
          case .success(let opened):
            lock.withLock { input = opened.driver }
            guard !isCancelled else {
              opened.driver.cancel()
              return
            }
            run(
              opened: opened, prepared: source, serviceID: serviceID,
              generation: generation, seekTo: seekTo)
          case .failure(let error):
            guard !isCancelled else { return }
            let failure: PlaybackFailure
            switch error as? InputFailure {
            case .cancelled: failure = .cancelled
            case .sourceChanged: failure = .sourceChanged
            case .unsupported: failure = .unsupported
            default:
              failure =
                error is CancellationError
                ? .cancelled : .failed(code: Int32(KIRINO_IO_ERROR.rawValue))
            }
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
    opened: OpenedInput, prepared: PreparedSource, serviceID: UInt16?, generation: UInt64,
    seekTo: PlaybackTime?
  ) {
    do {
      let native = try NativeInput(opened.driver)
      var source = native.source
      var config = KirinoAppleWorkerConfig()
      config.worker_generation = generation
      config.demux.service_id = serviceID ?? 0
      config.demux.observer = opened.analysis.handle
      config.demux.max_prepare_bytes = limits.maxPrepareBytes
      config.demux.max_recovery_bytes = limits.maxRecoveryBytes
      config.demux.max_prepare_milliseconds = limits.maxPrepareMilliseconds
      config.demux.max_recovery_milliseconds = limits.maxRecoveryMilliseconds
      config.decode.video_path = KIRINO_DECODE_PREFER_HARDWARE
      config.decode.max_frame_bytes = limits.maxMediaBytes
      config.max_kd_frames = limits.maxKDFrames
      config.max_kd_bytes = limits.maxKDBytes
      if let seekTo {
        config.seek_enabled = true
        config.seek_preroll_milliseconds = limits.seekPrerollMilliseconds
        config.seek = KirinoTime(
          value: seekTo.value, timescale: seekTo.timescale, epoch: 0, valid: seekTo.valid)
      }
      var worker: OpaquePointer?
      let openStatus = kirino_apple_worker_open(&source, &config, &worker)
      guard openStatus == KIRINO_OK, let worker else {
        if !isCancelled {
          _ = events.send(
            .failed(
              failure(openStatus, requestedService: seekTo == nil ? serviceID : nil),
              generation: generation))
        }
        return
      }
      defer {
        kirino_apple_worker_destroy(worker)
        withExtendedLifetime(native) {}
      }
      guard let catalog = kirino_apple_worker_catalog(worker) else {
        throw InputFailure.ioError
      }
      var format = KirinoInputInfo()
      kirino_apple_worker_input_info(worker, &format)
      var capabilities = prepared.capabilities(for: opened, format: format)
      let summary = copyCatalog(catalog, capabilities: capabilities)
      kirino_catalog_release(catalog)
      guard events.send(.catalog(summary, generation: generation)) else { return }
      var captions = kirino_apple_worker_captions(worker).map {
        CaptionTimeline(adopting: $0)
      }
      if let captions {
        guard events.send(.captions(captions, generation: generation)) else { return }
      }
      var appliedRevision: UInt64 = 0
      var rejectedCaptions: UInt64 = 0
      var catalogRevision = kirino_apple_worker_catalog_revision(worker)
      while !isCancelled {
        let selection = lock.withLock { audioSelection }
        if let selection, selection.revision != appliedRevision {
          let mode: KirinoAACSelection
          switch selection.dualMono {
          case .default: mode = KIRINO_AAC_DEFAULT
          case .main: mode = KIRINO_AAC_MAIN
          case .sub: mode = KIRINO_AAC_SUB
          }
          let status = kirino_apple_worker_select_audio(worker, selection.trackID, mode)
          guard status == KIRINO_OK else {
            _ = events.send(.failed(failure(status), generation: generation))
            return
          }
          appliedRevision = selection.revision
        }
        var raw: OpaquePointer?
        let status = kirino_apple_worker_next(worker, &raw)
        defer { if let raw { kirino_apple_media_release(raw) } }
        let currentCapabilities = prepared.capabilities(for: opened, format: format)
        if currentCapabilities != capabilities {
          capabilities = currentCapabilities
          guard events.send(.capabilities(capabilities, generation: generation)) else {
            return
          }
        }
        let revision = kirino_apple_worker_catalog_revision(worker)
        if revision != catalogRevision {
          catalogRevision = revision
          guard let catalog = kirino_apple_worker_catalog(worker) else {
            throw InputFailure.ioError
          }
          let updated = copyCatalog(catalog, capabilities: capabilities)
          kirino_catalog_release(catalog)
          guard events.send(.catalog(updated, generation: generation)) else { return }
          captions = kirino_apple_worker_captions(worker).map {
            CaptionTimeline(adopting: $0)
          }
          rejectedCaptions = 0
          guard events.send(.captions(captions, generation: generation)) else { return }
        }
        if let stats = captions?.stats, stats.rejected > rejectedCaptions {
          rejectedCaptions = stats.rejected
          let diagnostic = PlaybackDiagnostic(
            code: Int32(stats.last_status.rawValue), recoverable: true,
            limitReached: stats.last_status == KIRINO_LIMIT)
          guard events.send(.diagnostic(diagnostic, generation: generation)) else {
            return
          }
        }
        if status == KIRINO_AGAIN { continue }
        if status == KIRINO_OK, let raw {
          let media: OwnedMedia? = autoreleasepool {
            guard let sample = kirino_apple_media_sample(raw),
              let view = kirino_apple_media_view(raw)?.pointee
            else { return nil }
            return OwnedMedia(
              sample: sample, kind: view.kind == KIRINO_MEDIA_VIDEO ? .video : .audio,
              trackID: view.track_id, nativeEpoch: view.epoch,
              formatID: view.format_id,
              bytes: view.byte_count, audioRevision: appliedRevision)
          }
          guard let media else { throw InputFailure.ioError }
          guard events.send(.media(media, generation: generation)) else { return }
        } else if status == KIRINO_INVALID_DATA {
          guard
            events.send(
              .diagnostic(
                PlaybackDiagnostic(
                  code: Int32(status.rawValue), recoverable: true,
                  limitReached: false),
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
    case KIRINO_SOURCE_CHANGED: .sourceChanged
    case KIRINO_UNSUPPORTED: requestedService == nil ? .unsupported : .unavailableService
    case KIRINO_LIMIT: .limit
    default: .failed(code: Int32(status.rawValue))
    }
  }

  private func copyCatalog(_ catalog: OpaquePointer, capabilities: InputCapabilitySnapshot)
    -> PlaybackCatalog
  {
    let view = kirino_catalog_view(catalog)!.pointee
    let tracks = UnsafeBufferPointer(start: view.tracks, count: view.track_count).compactMap {
      track -> PlaybackTrack? in
      guard track.service_id == view.selected_service_id else { return nil }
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
      serviceID: view.selected_service_id, tracks: tracks, capabilities: capabilities)
  }
}

final class PlaybackIntent: @unchecked Sendable {
  private let lock = NSLock()
  private var desired: Double = 0
  private var desiredVolume: Float = 1
  private var desiredMuted = false
  var rate: Double { lock.withLock { desired } }
  func update(rate: Double) { lock.withLock { desired = rate } }
  var volume: (value: Float, muted: Bool) { lock.withLock { (desiredVolume, desiredMuted) } }
  func update(volume: Float) { lock.withLock { desiredVolume = volume } }
  func update(muted: Bool) { lock.withLock { desiredMuted = muted } }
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
