import AVFoundation
import CoreMedia
// SPDX-License-Identifier: MPL-2.0
import Foundation

public actor PlaybackSession {
  public private(set) var state = PlaybackState.idle
  private(set) var generation: UInt64 = 0
  private(set) var epoch: UInt64 = 0
  private(set) var acceptedStaleEvents = 0
  private(set) var deliveredVideoFrames = 0
  private(set) var deliveredAudioSamples = 0
  private(set) var peakPendingBytes = 0
  private let output: AppleOutput
  private let workerFactory: @Sendable () -> any MediaWorking
  private let limits = PlaybackLimits()
  private var worker: (any MediaWorking)?
  private var consumer: Task<Void, Never>?
  private var timer: Task<Void, Never>?
  private let wake = PlaybackWake()
  private let intent = PlaybackIntent()
  private var preparing: CheckedContinuation<PlaybackCatalog, Error>?
  private var pending: OwnedMedia?
  private var anchored = false
  private var inputEnded = false
  private var lastEnd = CMTime.invalid
  private var pumping = false
  private let eventStream: AsyncStream<PlaybackEvent>
  private let continuation: AsyncStream<PlaybackEvent>.Continuation

  public init() async {
    output = await MainActor.run { AppleOutput(backend: AppleRendererBackend()) }
    workerFactory = { MediaWorker() }
    let stream = AsyncStream.makeStream(
      of: PlaybackEvent.self, bufferingPolicy: .bufferingNewest(32))
    eventStream = stream.stream
    continuation = stream.continuation
  }

  @MainActor public var displayLayer: AVSampleBufferDisplayLayer? {
    (output.backend as? AppleRendererBackend)?.displayLayer
  }

  init(output: AppleOutput, workerFactory: @escaping @Sendable () -> any MediaWorking) {
    self.output = output
    self.workerFactory = workerFactory
    let stream = AsyncStream.makeStream(
      of: PlaybackEvent.self, bufferingPolicy: .bufferingNewest(32))
    eventStream = stream.stream
    continuation = stream.continuation
  }

  deinit {
    worker?.cancel()
    consumer?.cancel()
    timer?.cancel()
    wake.signal()
    continuation.finish()
  }

  public func events() -> AsyncStream<PlaybackEvent> { eventStream }

  public func prepare(_ source: PlaybackSource, serviceID: UInt16? = nil) async throws
    -> PlaybackCatalog
  {
    generation &+= 1
    epoch &+= 1
    let token = generation
    let previous = worker
    previous?.cancel()
    consumer?.cancel()
    timer?.cancel()
    timer = nil
    wake.signal()
    preparing?.resume(throwing: PlaybackFailure.cancelled)
    preparing = nil
    pending = nil
    anchored = false
    inputEnded = false
    lastEnd = .invalid
    deliveredVideoFrames = 0
    deliveredAudioSamples = 0
    peakPendingBytes = 0
    worker = nil
    setState(.preparing)
    await previous?.join()
    guard token == generation else { throw PlaybackFailure.cancelled }
    await output.flush(at: .zero, epoch: epoch)
    guard token == generation else { throw PlaybackFailure.cancelled }
    return try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation { continuation in
          preparing = continuation
          let current = workerFactory()
          worker = current
          let gate = wake
          consumer = Task { [weak self] in
            for await event in current.events {
              while !Task.isCancelled {
                let stamp = gate.stamp
                guard let accepted = await self?.receive(event) else {
                  current.cancel()
                  return
                }
                if accepted {
                  current.events.acknowledge()
                  break
                }
                await gate.wait(after: stamp)
              }
              if Task.isCancelled {
                current.cancel()
                return
              }
            }
          }
          current.start(source: source, serviceID: serviceID, generation: token)
        }
      }, onCancel: { [weak self] in Task { await self?.cancelPrepare(token) } })
  }

  private func cancelPrepare(_ token: UInt64) async {
    guard token == generation else { return }
    await stop()
  }

  public func play() async throws {
    guard state == .ready || state == .paused else { throw PlaybackFailure.invalidState }
    setState(.playing)
    if anchored { await applyRate() }
    timer = Task { [weak self] in
      while !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(10))
        guard !Task.isCancelled, await self?.pump() == true else { return }
      }
    }
    _ = await pump()
    wake.signal()
  }

  public func pause() async {
    guard state == .playing || state == .buffering else { return }
    setState(.paused)
    timer?.cancel()
    timer = nil
    await applyRate()
  }

  public func stop() async {
    generation &+= 1
    epoch &+= 1
    let token = generation
    let current = worker
    worker = nil
    current?.cancel()
    consumer?.cancel()
    consumer = nil
    timer?.cancel()
    timer = nil
    wake.signal()
    preparing?.resume(throwing: PlaybackFailure.cancelled)
    preparing = nil
    pending = nil
    setState(.idle)
    await applyRate()
    await current?.join()
    guard token == generation else { return }
    await output.flush(at: .zero, epoch: epoch)
  }

  func receive(_ event: WorkerEvent) async -> Bool {
    guard event.generation == generation else { return true }
    switch event {
    case .catalog(let catalog, _):
      guard state == .preparing else { return true }
      guard catalog.tracks.contains(where: { $0.kind == .audio || $0.kind == .video }) else {
        fail(.unsupported)
        return true
      }
      setState(.ready)
      continuation.yield(.catalog(catalog))
      let completion = preparing
      preparing = nil
      completion?.resume(returning: catalog)
    case .media(let media, _):
      guard state == .ready || state == .playing || state == .paused || state == .buffering else {
        return true
      }
      guard media.bytes <= limits.maxMediaBytes else {
        fail(.limit)
        return true
      }
      let total = media.bytes + (pending?.bytes ?? 0)
      peakPendingBytes = max(peakPendingBytes, total)
      guard total <= limits.maxPendingBytes else {
        fail(.limit)
        return true
      }
      guard pending == nil else { return false }
      pending = media
      _ = await pump()
    case .diagnostic(let diagnostic, _): continuation.yield(.diagnostic(diagnostic))
    case .failed(let failure, _): fail(failure)
    case .ended:
      inputEnded = true
      _ = await pump()
    }
    return true
  }

  func pump() async -> Bool {
    guard state == .playing else { return false }
    guard !pumping else { return true }
    pumping = true
    defer { pumping = false }
    let token = generation
    if let media = pending {
      let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
      if !anchored {
        await output.flush(at: pts, epoch: epoch)
        guard token == generation, state == .playing else { return false }
        anchored = true
        refreshIntent()
      }
      let result =
        await
        (media.kind == .video
        ? output.enqueueVideo(media.sample, epoch: epoch)
        : output.enqueueAudio(media.sample, epoch: epoch))
      guard token == generation else { return false }
      switch result {
      case .accepted:
        pending = nil
        if media.kind == .video {
          deliveredVideoFrames += 1
        } else {
          deliveredAudioSamples += CMSampleBufferGetNumSamples(media.sample)
        }
        let end = CMTimeAdd(pts, CMSampleBufferGetDuration(media.sample))
        if !lastEnd.isNumeric || CMTimeCompare(end, lastEnd) > 0 { lastEnd = end }
        await applyRate()
        wake.signal()
      case .backpressure: break
      case .failed, .stale:
        fail(.failed(code: -1))
        return false
      }
    }
    let position = await output.currentTime
    guard token == generation, state == .playing else { return false }
    continuation.yield(.position(PlaybackTime(position, epoch: epoch)))
    if inputEnded, pending == nil, !lastEnd.isNumeric || CMTimeCompare(position, lastEnd) >= 0 {
      setState(.ended)
      await applyRate()
      return false
    }
    return true
  }

  private func fail(_ failure: PlaybackFailure) {
    worker?.cancel()
    wake.signal()
    setState(.failed)
    let output = output
    let intent = intent
    Task { @MainActor in output.setRate(intent.rate, at: .invalid) }
    let completion = preparing
    preparing = nil
    completion?.resume(throwing: failure)
  }
  private func applyRate() async {
    let intent = intent
    let output = output
    await MainActor.run { output.setRate(intent.rate, at: .invalid) }
  }
  private func refreshIntent() { intent.update(rate: state == .playing && anchored ? 1 : 0) }
  private func setState(_ value: PlaybackState) {
    state = value
    refreshIntent()
    continuation.yield(.state(value))
  }
}
