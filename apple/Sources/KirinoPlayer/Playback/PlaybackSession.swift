// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import CoreMedia
import Foundation

public actor PlaybackSession {
  private struct Run: Sendable {
    let worker: any MediaWorking
    let generation: UInt64
  }
  private struct Seeking {
    let requested: PlaybackTime
    var resume: Bool
    var completion: CheckedContinuation<SeekResult, Error>?
  }
  public private(set) var state = PlaybackState.idle
  private(set) var generation: UInt64 = 0
  private(set) var epoch: UInt64 = 0
  private(set) var acceptedStaleEvents = 0
  private(set) var deliveredVideoFrames = 0
  private(set) var deliveredAudioSamples = 0
  private(set) var peakPendingBytes = 0
  private(set) var activeWorkers = 0
  private(set) var automaticReconnectCount = 0
  private let output: AppleOutput
  private let workerFactory: @Sendable () -> any MediaWorking
  private let limits: PlaybackLimits
  private let recovery: RecoveryPolicy
  private var run: Run?
  private var retirement: Task<Void, Never>?
  private var activeGenerations: Set<UInt64> = []
  private var consumer: Task<Void, Never>?
  private var timer: Task<Void, Never>?
  private var operationDeadline: Task<Void, Never>?
  private let wake = PlaybackWake()
  private let intent = PlaybackIntent()
  private var preparing: CheckedContinuation<PlaybackCatalog, Error>?
  private var seeking: Seeking?
  private var source: PlaybackSource?
  private var serviceID: UInt16?
  private var sourceEpochFloor: UInt64 = 0
  private var catalog: PlaybackCatalog?
  private var pending: OwnedMedia?
  private var anchored = false
  private var inputEnded = false
  private var terminalFailure: PlaybackFailure?
  private var lastEnd = CMTime.invalid
  private var pumping = false
  private let eventStream: AsyncStream<PlaybackEvent>
  private let continuation: AsyncStream<PlaybackEvent>.Continuation

  public init() async {
    let chosen = PlaybackLimits()
    limits = chosen
    recovery = RecoveryPolicy(limits: chosen)
    output = await MainActor.run { AppleOutput(backend: AppleRendererBackend()) }
    workerFactory = { MediaWorker(limits: chosen) }
    let stream = AsyncStream.makeStream(
      of: PlaybackEvent.self, bufferingPolicy: .bufferingNewest(32))
    eventStream = stream.stream
    continuation = stream.continuation
  }

  @MainActor public var displayLayer: AVSampleBufferDisplayLayer? {
    (output.backend as? AppleRendererBackend)?.displayLayer
  }

  init(
    output: AppleOutput, limits: PlaybackLimits = PlaybackLimits(),
    workerFactory: @escaping @Sendable () -> any MediaWorking
  ) {
    self.output = output
    self.limits = limits
    recovery = RecoveryPolicy(limits: limits)
    self.workerFactory = workerFactory
    let stream = AsyncStream.makeStream(
      of: PlaybackEvent.self, bufferingPolicy: .bufferingNewest(32))
    eventStream = stream.stream
    continuation = stream.continuation
  }

  deinit {
    run?.worker.cancel()
    consumer?.cancel()
    timer?.cancel()
    operationDeadline?.cancel()
    wake.signal()
    continuation.finish()
  }
  public func events() -> AsyncStream<PlaybackEvent> { eventStream }

  // Each successor joins the entire retirement chain before opening input.
  private func beginOperation(_ state: PlaybackState) -> (UInt64, Task<Void, Never>) {
    generation &+= 1
    epoch &+= 1
    let previous = run
    run = nil
    previous?.worker.cancel()
    consumer?.cancel()
    consumer = nil
    timer?.cancel()
    timer = nil
    operationDeadline?.cancel()
    operationDeadline = nil
    wake.signal()
    preparing?.resume(throwing: PlaybackFailure.cancelled)
    preparing = nil
    seeking?.completion?.resume(throwing: PlaybackFailure.cancelled)
    seeking = nil
    pending = nil
    anchored = false
    inputEnded = false
    terminalFailure = nil
    lastEnd = .invalid
    setState(state)
    let earlier = retirement
    let joined = Task { [weak self] in
      await earlier?.value
      if let previous {
        await previous.worker.join()
        await self?.joined(previous.generation)
      }
    }
    retirement = joined
    return (generation, joined)
  }
  private func joined(_ generation: UInt64) {
    activeGenerations.remove(generation)
    activeWorkers = activeGenerations.count
  }
  private func resetStatistics() {
    deliveredVideoFrames = 0
    deliveredAudioSamples = 0
    peakPendingBytes = 0
  }

  public func prepare(_ source: PlaybackSource, serviceID: UInt16? = nil) async throws
    -> PlaybackCatalog
  {
    let (token, joined) = beginOperation(.preparing)
    self.source = source
    self.serviceID = serviceID
    sourceEpochFloor = epoch
    catalog = nil
    resetStatistics()
    await applyRate()
    await joined.value
    guard token == generation else { throw PlaybackFailure.cancelled }
    await output.flush(at: .zero, epoch: epoch)
    guard token == generation else { throw PlaybackFailure.cancelled }
    return try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation { completion in
          preparing = completion
          launch(source: source, serviceID: serviceID, generation: token, seekTo: nil)
        }
      }, onCancel: { [weak self] in Task { await self?.cancelOperation(token) } })
  }

  public func seek(to requested: PlaybackTime) async throws -> SeekResult {
    guard let source, let catalog else { throw PlaybackFailure.invalidState }
    guard catalog.finite, catalog.seekable else { throw PlaybackFailure.unsupported }
    guard requested.valid, requested.value >= 0,
      requested.epoch == 0 || (requested.epoch >= sourceEpochFloor && requested.epoch <= epoch)
    else { throw PlaybackFailure.invalidValue }
    guard
      state == .ready || state == .playing || state == .paused || state == .buffering
        || state == .ended
        || seeking != nil
    else {
      throw PlaybackFailure.invalidState
    }
    let resume = seeking?.resume ?? (state == .playing || state == .buffering)
    let selected = serviceID
    let (token, joined) = beginOperation(.preparing)
    seeking = Seeking(requested: requested, resume: resume)
    resetStatistics()
    await applyRate()
    await joined.value
    guard token == generation else { throw PlaybackFailure.cancelled }
    await output.flush(at: .zero, epoch: epoch)
    guard token == generation else { throw PlaybackFailure.cancelled }
    return try await withTaskCancellationHandler(
      operation: {
        try await withCheckedThrowingContinuation { completion in
          seeking?.completion = completion
          launch(source: source, serviceID: selected, generation: token, seekTo: requested)
        }
      }, onCancel: { [weak self] in Task { await self?.cancelOperation(token) } })
  }

  private func launch(
    source: PlaybackSource, serviceID: UInt16?, generation: UInt64, seekTo: PlaybackTime?
  ) {
    let current = workerFactory()
    run = Run(worker: current, generation: generation)
    activeGenerations.insert(generation)
    activeWorkers = activeGenerations.count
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
      await current.join()
      await self?.joined(generation)
    }
    current.start(source: source, serviceID: serviceID, generation: generation, seekTo: seekTo)
    let milliseconds =
      seekTo == nil ? limits.maxPrepareMilliseconds : limits.maxRecoveryMilliseconds
    operationDeadline = Task { [weak self] in
      try? await Task.sleep(for: .milliseconds(milliseconds))
      guard !Task.isCancelled else { return }
      await self?.expireOperation(generation)
    }
  }
  private func expireOperation(_ token: UInt64) {
    guard token == generation, state == .preparing else { return }
    fail(.limit)
  }
  private func cancelOperation(_ token: UInt64) async {
    guard token == generation else { return }
    await stop()
  }

  public func play() async throws {
    if seeking != nil {
      seeking?.resume = true
      return
    }
    guard state == .ready || state == .paused else { throw PlaybackFailure.invalidState }
    setState(.playing)
    if anchored { await applyRate() }
    startTimer()
    _ = await pump()
    wake.signal()
  }
  public func pause() async {
    if seeking != nil {
      seeking?.resume = false
      return
    }
    guard state == .playing || state == .buffering else { return }
    setState(.paused)
    timer?.cancel()
    timer = nil
    await applyRate()
  }
  public func stop() async {
    let (token, joined) = beginOperation(.idle)
    source = nil
    catalog = nil
    await applyRate()
    await joined.value
    guard token == generation else { return }
    await output.flush(at: .zero, epoch: epoch)
  }

  private func startTimer() {
    guard timer == nil else { return }
    let interval = limits.monitorMilliseconds
    timer = Task { [weak self] in
      while !Task.isCancelled {
        try? await Task.sleep(for: .milliseconds(interval))
        guard !Task.isCancelled, await self?.pump() == true else { return }
      }
    }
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
      self.catalog = catalog
      continuation.yield(.catalog(catalog))
      if seeking == nil {
        operationDeadline?.cancel()
        operationDeadline = nil
        setState(.ready)
        let completion = preparing
        preparing = nil
        completion?.resume(returning: catalog)
      }
    case .media(let media, _):
      guard
        state == .ready || state == .playing || state == .paused || state == .buffering
          || seeking != nil
      else { return true }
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
      if seeking != nil {
        await finishSeek(with: media)
      } else {
        if state == .buffering, recovery.canResume(pendingFrames: 1) { setState(.playing) }
        _ = await pump()
      }
    case .diagnostic(let diagnostic, _): continuation.yield(.diagnostic(diagnostic))
    case .failed(let failure, _):
      if seeking == nil, failure == .failed(code: 6), pending != nil || lastEnd.isNumeric {
        terminalFailure = failure
        inputEnded = true
        if state == .buffering { setState(.playing) }
        _ = await pump()
      } else {
        fail(failure)
      }
    case .ended:
      if seeking != nil {
        fail(.failed(code: 2))
        return true
      }
      inputEnded = true
      if state == .buffering { setState(.playing) }
      _ = await pump()
    }
    return true
  }

  private func finishSeek(with media: OwnedMedia) async {
    let token = generation
    let pts = CMSampleBufferGetPresentationTimeStamp(media.sample)
    guard pts.isNumeric else {
      fail(.failed(code: 5))
      return
    }
    await output.flush(at: pts, epoch: epoch)
    guard token == generation, let seek = seeking else { return }
    seeking = nil
    operationDeadline?.cancel()
    operationDeadline = nil
    anchored = true
    setState(seek.resume ? .playing : .paused)
    let result = SeekResult(requested: seek.requested, actual: PlaybackTime(pts, epoch: epoch))
    seek.completion?.resume(returning: result)
    if seek.resume {
      startTimer()
      _ = await pump()
    }
    wake.signal()
  }

  func pump() async -> Bool {
    guard state == .playing || state == .buffering else { return false }
    guard !pumping else { return true }
    pumping = true
    defer { pumping = false }
    guard state == .playing else { return true }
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
      if let failure = terminalFailure {
        fail(failure)
      } else {
        setState(.ended)
        await applyRate()
      }
      return false
    }
    if recovery.starved(
      at: position, suppliedEnd: lastEnd, pendingFrames: pending == nil ? 0 : 1,
      terminal: inputEnded)
    {
      setState(.buffering)
      await applyRate()
    }
    return true
  }

  private func fail(_ failure: PlaybackFailure) {
    operationDeadline?.cancel()
    operationDeadline = nil
    run?.worker.cancel()
    wake.signal()
    setState(.failed)
    continuation.yield(.diagnostic(failure.diagnostic))
    let output = output
    let intent = intent
    Task { @MainActor in output.setRate(intent.rate, at: .invalid) }
    preparing?.resume(throwing: failure)
    preparing = nil
    seeking?.completion?.resume(throwing: failure)
    seeking = nil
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
