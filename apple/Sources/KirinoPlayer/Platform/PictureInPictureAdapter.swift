// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

public enum PictureInPictureState: Sendable, Equatable {
  case unavailable, preparing, ready, starting, active, stopping, failed
}
public enum PictureInPictureFailure: Error, Sendable, Equatable {
  case notSupported, notPossible, unsupportedPixelFormat, observationUnavailable, resourceLimit,
    startFailed, timeout, cancelled
}
public struct PictureInPictureUpdate: Sendable, Equatable {
  public let state: PictureInPictureState
  public let operationRevision: UInt64
  public let failure: PictureInPictureFailure?
}
enum PictureInPictureControllerEvent: Sendable {
  case possibleChanged, didStart, didStop
  case failed(PictureInPictureFailure)
}
struct PictureInPictureCallbacks: Sendable {
  let event:
    @MainActor @Sendable (any PictureInPictureControlling, PictureInPictureControllerEvent) ->
      Void
  var isCurrent: @MainActor @Sendable () -> Bool = { true }
}
@MainActor protocol PictureInPictureControlling: AnyObject, Sendable {
  var possible: Bool { get }
  func start()
  func stop()
  func invalidate()
  func invalidatePlaybackState()
  func retire() async
}
@MainActor final class PictureInPictureLifecycle {
  private(set) var state: PictureInPictureState
  private(set) var operationRevision: UInt64
  private(set) var failure: PictureInPictureFailure?
  private let supported: Bool
  private let timeout: Duration
  private let factory:
    @MainActor @Sendable (PictureInPictureCallbacks) async throws ->
      any PictureInPictureControlling
  private let retire: @MainActor @Sendable () async -> Void
  private var incarnation: UUID?
  private var controller: (any PictureInPictureControlling)?
  private var startCompletion: CheckedContinuation<Void, Error>?
  private var stopCompletion: CheckedContinuation<Void, Never>?
  private var prepareTask: Task<Void, Never>?
  private var timeoutTask: Task<Void, Never>?
  private var stoppingRequested = false
  private var stopTask: Task<Void, Never>?
  private var retirement: Task<Void, Never>?
  private var subscribers: [UUID: AsyncStream<PictureInPictureUpdate>.Continuation] = [:]
  init(
    supported: Bool, operationRevision: UInt64 = 0, timeout: Duration = .seconds(5),
    factory:
      @escaping @MainActor @Sendable (PictureInPictureCallbacks) async throws ->
      any PictureInPictureControlling,
    retire: @escaping @MainActor @Sendable () async -> Void = {}
  ) {
    self.supported = supported
    self.operationRevision = operationRevision
    self.timeout = timeout
    self.factory = factory
    self.retire = retire
    state = supported ? .ready : .unavailable
    failure = supported ? nil : .notSupported
  }
  func updates() -> AsyncStream<PictureInPictureUpdate> {
    let stream = AsyncStream.makeStream(
      of: PictureInPictureUpdate.self, bufferingPolicy: .bufferingNewest(1))
    guard subscribers.count < 8 else {
      stream.continuation.finish()
      return stream.stream
    }
    let id = UUID()
    subscribers[id] = stream.continuation
    stream.continuation.yield(update)
    stream.continuation.onTermination = { [weak self] _ in
      Task { @MainActor in self?.subscribers[id] = nil }
    }
    return stream.stream
  }
  private var update: PictureInPictureUpdate {
    PictureInPictureUpdate(state: state, operationRevision: operationRevision, failure: failure)
  }
  private func setState(_ value: PictureInPictureState, failure: PictureInPictureFailure? = nil) {
    state = value
    self.failure = failure
    for continuation in subscribers.values { continuation.yield(update) }
  }
  func start() async throws {
    guard supported else { throw PictureInPictureFailure.notSupported }
    guard !stoppingRequested else { throw PictureInPictureFailure.notPossible }
    if state == .active { return }
    guard state == .ready || state == .failed, operationRevision < .max else {
      throw PictureInPictureFailure.notPossible
    }
    operationRevision += 1
    let id = UUID()
    incarnation = id
    setState(.preparing)
    try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { continuation in
        startCompletion = continuation
        armTimeout(id)
        prepareTask = Task { [self] in
          await retirement?.value
          guard incarnation == id, state == .preparing else { return }
          do {
            let controller = try await factory(
              PictureInPictureCallbacks(
                event: { [weak self] sender, event in
                  guard let self else {
                    sender.stop()
                    sender.invalidate()
                    return
                  }
                  self.receive(event, from: sender, incarnation: id)
                },
                isCurrent: { [weak self] in
                  self?.incarnation == id && self?.stoppingRequested == false
                }))
            guard incarnation == id, state == .preparing else {
              controller.stop()
              controller.invalidate()
              await controller.retire()
              return
            }
            self.controller = controller
            beginIfPossible()
          } catch {
            guard incarnation == id else { return }
            fail(error as? PictureInPictureFailure ?? .startFailed)
          }
        }
      }
    } onCancel: {
      Task { @MainActor [weak self] in
        guard let self, self.incarnation == id else { return }
        self.fail(.cancelled)
      }
    }
  }
  private func beginIfPossible() {
    guard state == .preparing, let controller, controller.possible else { return }
    setState(.ready)
    setState(.starting)
    controller.start()
  }
  private func armTimeout(_ id: UUID) {
    timeoutTask?.cancel()
    timeoutTask = Task { [weak self, timeout] in
      try? await Task.sleep(for: timeout)
      guard !Task.isCancelled, let self, self.incarnation == id else { return }
      self.fail(self.state == .preparing && self.controller != nil ? .notPossible : .timeout)
    }
  }
  private func receive(
    _ event: PictureInPictureControllerEvent,
    from sender: any PictureInPictureControlling, incarnation id: UUID
  ) {
    guard incarnation == id else {
      if case .didStart = event { sender.stop() }
      sender.invalidate()
      return
    }
    switch event {
    case .possibleChanged: beginIfPossible()
    case .didStart:
      guard state == .starting, !stoppingRequested else {
        sender.stop()
        return
      }
      timeoutTask?.cancel()
      setState(.active)
      startCompletion?.resume()
      startCompletion = nil
    case .didStop:
      finishStop()
    case .failed(let failure): fail(failure)
    }
  }
  func stop() async {
    if let stopTask {
      await stopTask.value
      await retirement?.value
      return
    }
    guard incarnation != nil else {
      await retirement?.value
      return
    }
    if operationRevision < .max { operationRevision += 1 }
    stoppingRequested = true
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    startCompletion = nil
    prepareTask?.cancel()
    prepareTask = nil
    timeoutTask?.cancel()
    let task = Task { [self] in
      await withCheckedContinuation { continuation in
        stopCompletion = continuation
        setState(.stopping)
        guard let controller else {
          finishStop()
          return
        }
        if let incarnation { armTimeout(incarnation) }
        controller.stop()
      }
    }
    stopTask = task
    await task.value
    await retirement?.value
  }
  private func finishStop() {
    stoppingRequested = false
    timeoutTask?.cancel()
    timeoutTask = nil
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    startCompletion = nil
    stopCompletion?.resume()
    stopCompletion = nil
    stopTask = nil
    retireController()
    setState(supported ? .ready : .unavailable)
  }
  func fail(_ failure: PictureInPictureFailure) {
    stoppingRequested = false
    timeoutTask?.cancel()
    timeoutTask = nil
    prepareTask?.cancel()
    prepareTask = nil
    startCompletion?.resume(throwing: failure)
    startCompletion = nil
    stopCompletion?.resume()
    stopCompletion = nil
    stopTask = nil
    controller?.stop()
    retireController()
    setState(.failed, failure: failure)
  }
  private func retireController() {
    incarnation = nil
    let retired = controller
    retired?.invalidate()
    controller = nil
    let earlier = retirement
    retirement = Task { [retire] in
      await earlier?.value
      await retired?.retire()
      await retire()
    }
  }
  func invalidatePlaybackState() { controller?.invalidatePlaybackState() }
  deinit {
    prepareTask?.cancel()
    timeoutTask?.cancel()
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    stopCompletion?.resume()
    for continuation in subscribers.values { continuation.finish() }
    let controller = controller
    let retire = retire
    Task { @MainActor in
      guard let controller else { return }
      controller.stop()
      controller.invalidate()
      await controller.retire()
      await retire()
    }
  }
}

enum PictureInPictureRange {
  static func make(hasContent: Bool, live: Bool, known: SeekTimeRange?, current: PlaybackTime)
    -> CMTimeRange
  {
    guard hasContent, current.valid else { return .invalid }
    if live { return CMTimeRange(start: .zero, duration: .positiveInfinity) }
    guard let known, known.start.valid, known.end.valid,
      CMTimeCompare(known.end.cmTime, known.start.cmTime) > 0,
      CMTimeCompare(current.cmTime, known.start.cmTime) >= 0,
      CMTimeCompare(current.cmTime, known.end.cmTime) < 0
    else { return .invalid }
    let duration = CMTimeSubtract(known.end.cmTime, known.start.cmTime)
    guard duration.isNumeric, CMTimeCompare(duration, .zero) > 0 else { return .invalid }
    return CMTimeRange(start: known.start.cmTime, duration: duration)
  }
}
final class PictureInPictureQueryCache: @unchecked Sendable {
  private let lock = NSLock()
  private var valid = true
  private var isPaused = true
  private var timeRange = CMTimeRange.invalid
  var paused: Bool { lock.withLock { valid ? isPaused : true } }
  var range: CMTimeRange { lock.withLock { valid ? timeRange : .invalid } }
  @discardableResult func update(paused: Bool, range: CMTimeRange) -> Bool {
    lock.withLock {
      guard valid else { return false }
      let changed = isPaused != paused || timeRange != range
      isPaused = paused
      timeRange = range
      return changed
    }
  }
  func invalidate() {
    lock.withLock {
      valid = false
      isPaused = true
      timeRange = .invalid
    }
  }
}
@MainActor final class PictureInPictureCompletion {
  private var handler: (@MainActor @Sendable (Bool) -> Void)?
  private var timer: Task<Void, Never>?
  init(timeout: Duration = .seconds(5), handler: @escaping @MainActor @Sendable (Bool) -> Void) {
    self.handler = handler
    timer = Task { [weak self] in
      try? await Task.sleep(for: timeout)
      guard !Task.isCancelled else { return }
      self?.finish(false)
    }
  }
  func finish(_ success: Bool) {
    let callback = handler
    handler = nil
    timer?.cancel()
    timer = nil
    callback?(success)
  }
  deinit {
    timer?.cancel()
    let handler = handler
    Task { @MainActor in handler?(false) }
  }
}
struct PictureInPictureObservationGate {
  private var missingSince: ContinuousClock.Instant?
  mutating func check(
    active: Bool, submitted: Bool, observed: Bool,
    at now: ContinuousClock.Instant = .now
  ) -> PictureInPictureFailure? {
    guard active, submitted, !observed else {
      missingSince = nil
      return nil
    }
    guard let missingSince else {
      self.missingSince = now
      return nil
    }
    return missingSince.duration(to: now) >= .seconds(5) ? .observationUnavailable : nil
  }
}
struct PictureInPicturePlaybackSnapshot: Sendable {
  let sourceIncarnation: UInt64
  let generation: UInt64
  let paused: Bool
  let range: CMTimeRange
  let capabilityRevision: UInt64
  let failure: PictureInPictureFailure?
  let hasSource: Bool
  let submittedVideo: Bool
  let observedVideo: Bool
}

#if os(iOS)
  import AVFoundation
  import AVKit

  @MainActor public final class PictureInPictureAdapter {
    private let session: PlaybackSession
    private lazy var lifecycle = PictureInPictureLifecycle(
      supported: AVPictureInPictureController.isPictureInPictureSupported(),
      factory: { [weak self] callbacks in
        guard let self else { throw PictureInPictureFailure.cancelled }
        return try await self.makeController(callbacks)
      })
    private func makeController(_ callbacks: PictureInPictureCallbacks) async throws
      -> any PictureInPictureControlling
    {
      let snapshot = await session.pictureInPicturePlaybackSnapshot()
      guard snapshot.hasSource, callbacks.isCurrent() else {
        throw PictureInPictureFailure.notPossible
      }
      let controller = NativePictureInPictureController(
        session: session,
        sourceIncarnation: snapshot.sourceIncarnation, callbacks: callbacks,
        restore: { [weak self] in await self?.restoreUserInterface?() ?? false })
      do {
        try await controller.prepare()
        return controller
      } catch {
        controller.invalidate()
        await controller.retire()
        throw error
      }
    }
    public var restoreUserInterface: (@MainActor @Sendable () async -> Bool)?
    public init(session: PlaybackSession) { self.session = session }
    public var state: PictureInPictureState { lifecycle.state }
    public func updates() -> AsyncStream<PictureInPictureUpdate> { lifecycle.updates() }
    public func start() async throws {
      let source = await session.pictureInPicturePlaybackSnapshot().sourceIncarnation
      try await lifecycle.start()
      let current = await session.pictureInPicturePlaybackSnapshot()
      guard current.hasSource, current.sourceIncarnation == source else {
        await lifecycle.stop()
        throw PictureInPictureFailure.cancelled
      }
    }
    public func stop() async { await lifecycle.stop() }
  }

  private final class PictureInPictureRestoreHandler: @unchecked Sendable {
    let handler: (Bool) -> Void
    init(_ handler: @escaping (Bool) -> Void) { self.handler = handler }
  }

  @MainActor
  private final class NativePictureInPictureController: NSObject,
    PictureInPictureControlling, AVPictureInPictureControllerDelegate,
    AVPictureInPictureSampleBufferPlaybackDelegate
  {
    private let session: PlaybackSession
    private let sourceIncarnation: UInt64
    private let binding = UUID()
    private let callbacks: PictureInPictureCallbacks
    private let restore: @MainActor @Sendable () async -> Bool
    private let layer = AVSampleBufferDisplayLayer()
    nonisolated private let cache = PictureInPictureQueryCache()
    private var system: AVPictureInPictureController!
    private var possibleObservation: NSKeyValueObservation?
    private var monitor: Task<Void, Never>?
    private var cleanup: Task<Void, Never>?
    private var completions: [UUID: PictureInPictureCompletion] = [:]
    private var invalidated = false
    private var capabilityRevision: UInt64 = 0
    private var observationGate = PictureInPictureObservationGate()
    init(
      session: PlaybackSession, sourceIncarnation: UInt64,
      callbacks: PictureInPictureCallbacks,
      restore: @escaping @MainActor @Sendable () async -> Bool
    ) {
      self.session = session
      self.sourceIncarnation = sourceIncarnation
      self.callbacks = callbacks
      self.restore = restore
      super.init()
      system = AVPictureInPictureController(
        contentSource: .init(
          sampleBufferDisplayLayer: layer, playbackDelegate: self))
      system.delegate = self
      possibleObservation = system.observe(\.isPictureInPicturePossible, options: [.new]) {
        [weak self] _, _ in
        Task { @MainActor in
          guard let self else { return }
          self.callbacks.event(self, .possibleChanged)
        }
      }
    }
    func prepare() async throws {
      try await session.connectPictureInPicture(
        VideoRendererHandle(layer.sampleBufferRenderer),
        binding: binding, sourceIncarnation: sourceIncarnation)
      guard callbacks.isCurrent(), !invalidated else {
        await session.disconnectPictureInPicture(binding: binding)
        throw PictureInPictureFailure.cancelled
      }
      await refresh()
      monitor = Task { [weak self] in
        while !Task.isCancelled {
          await self?.refresh()
          try? await Task.sleep(for: .milliseconds(20))
        }
      }
    }
    private func refresh() async {
      let snapshot = await session.pictureInPicturePlaybackSnapshot()
      guard !invalidated else { return }
      guard snapshot.hasSource, snapshot.sourceIncarnation == sourceIncarnation else {
        callbacks.event(self, .failed(.cancelled))
        return
      }
      if let failure = snapshot.failure {
        callbacks.event(self, .failed(failure))
        return
      }
      if let failure = observationGate.check(
        active: system.isPictureInPictureActive,
        submitted: snapshot.submittedVideo, observed: snapshot.observedVideo)
      {
        callbacks.event(self, .failed(failure))
        return
      }
      capabilityRevision = snapshot.capabilityRevision
      if cache.update(paused: snapshot.paused, range: snapshot.range) {
        system.invalidatePlaybackState()
      }
    }
    var possible: Bool { !invalidated && system.isPictureInPicturePossible }
    func start() {
      guard !invalidated else { return }
      system.startPictureInPicture()
    }
    func stop() { system.stopPictureInPicture() }
    func invalidatePlaybackState() { if !invalidated { system.invalidatePlaybackState() } }
    func invalidate() {
      guard !invalidated else { return }
      invalidated = true
      cache.invalidate()
      monitor?.cancel()
      monitor = nil
      possibleObservation = nil
      let pending = Array(completions.values)
      completions.removeAll()
      for completion in pending { completion.finish(false) }
      system.stopPictureInPicture()
      system.delegate = nil
      system.contentSource = nil
      cleanup = Task { [session, binding] in
        await session.disconnectPictureInPicture(binding: binding)
      }
    }
    func retire() async {
      invalidate()
      await cleanup?.value
    }
    private func completion(_ handler: @escaping @MainActor @Sendable (Bool) -> Void)
      -> PictureInPictureCompletion?
    {
      guard !invalidated, callbacks.isCurrent(), completions.count < 8 else {
        handler(false)
        return nil
      }
      let id = UUID()
      let completion = PictureInPictureCompletion { [weak self] success in
        self?.completions[id] = nil
        handler(success)
      }
      completions[id] = completion
      return completion
    }
    nonisolated func pictureInPictureControllerDidStartPictureInPicture(
      _ pictureInPictureController: AVPictureInPictureController
    ) {
      Task { @MainActor [weak self] in
        guard let self else { return }
        self.callbacks.event(self, .didStart)
      }
    }
    nonisolated func pictureInPictureControllerDidStopPictureInPicture(
      _ pictureInPictureController: AVPictureInPictureController
    ) {
      Task { @MainActor [weak self] in
        guard let self else { return }
        self.callbacks.event(self, .didStop)
      }
    }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController,
      failedToStartPictureInPictureWithError error: Error
    ) {
      Task { @MainActor [weak self] in
        guard let self else { return }
        self.callbacks.event(self, .failed(.startFailed))
      }
    }
    nonisolated func pictureInPictureControllerTimeRangeForPlayback(
      _ pictureInPictureController: AVPictureInPictureController
    ) -> CMTimeRange { cache.range }
    nonisolated func pictureInPictureControllerIsPlaybackPaused(
      _ pictureInPictureController: AVPictureInPictureController
    ) -> Bool { cache.paused }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController, setPlaying playing: Bool
    ) {
      Task { @MainActor [weak self] in
        guard let self, !invalidated, callbacks.isCurrent() else { return }
        await session.pictureInPictureSetPlaying(
          playing, sourceIncarnation: sourceIncarnation)
        await refresh()
      }
    }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController,
      skipByInterval skipInterval: CMTime, completion: @escaping @Sendable () -> Void
    ) {
      Task { @MainActor [weak self] in
        guard let self else {
          completion()
          return
        }
        guard let once = self.completion({ _ in completion() }) else { return }
        let result = await session.pictureInPictureSkip(
          skipInterval, sourceIncarnation: sourceIncarnation,
          capabilityRevision: capabilityRevision)
        once.finish(result)
        await refresh()
      }
    }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController,
      restoreUserInterfaceForPictureInPictureStopWithCompletionHandler completionHandler:
        @escaping (Bool) -> Void
    ) {
      let callback = PictureInPictureRestoreHandler(completionHandler)
      Task { @MainActor [weak self] in
        guard let self else {
          callback.handler(false)
          return
        }
        guard let once = completion({ callback.handler($0) }) else { return }
        once.finish(await restore())
      }
    }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController,
      didTransitionToRenderSize newRenderSize: CMVideoDimensions
    ) {}
  }
#endif
