// SPDX-License-Identifier: MPL-2.0
import CoreMedia
import Foundation

public enum PictureInPictureState: Sendable, Equatable {
  case unavailable, idle, preparing, ready, starting, active, stopping, failed
}
/// Captions in PiP video. Burning them in renders and composites a copy of every frame;
/// `.off` shows the video alone at the cost of normal playback.
public enum PictureInPictureCaptions: Sendable, Equatable { case burnedIn, off }
public enum PictureInPictureFailure: Error, Sendable, Equatable {
  case notSupported, notPossible, unsupportedPixelFormat, observationUnavailable, resourceLimit,
    startFailed, timeout, cancelled
}
public struct PictureInPictureUpdate: Sendable, Equatable {
  public let state: PictureInPictureState
  public let operationRevision: UInt64
  public let isPossible: Bool
  public let failure: PictureInPictureFailure?
}
enum PictureInPictureStopOutcome: Sendable, Equatable {
  case returnedInline, closed
}
struct PictureInPictureEpisode {
  private struct Active {
    let id: UUID
    var restoredInline = false
  }
  private var active: Active?
  var id: UUID? { active?.id }
  @discardableResult mutating func begin() -> UUID {
    if let active { return active.id }
    let id = UUID()
    active = Active(id: id)
    return id
  }
  mutating func restoredInline(episode: UUID) {
    guard active?.id == episode else { return }
    active?.restoredInline = true
  }
  mutating func finish(returningToVisibleInline: Bool = false) -> PictureInPictureStopOutcome? {
    defer { active = nil }
    return active.map { $0.restoredInline || returningToVisibleInline ? .returnedInline : .closed }
  }
  mutating func invalidate() { active = nil }
}
enum PictureInPictureControllerEvent: Sendable {
  case possibleChanged, willStart, didStart, playbackEnded, sourceInvalidated
  case didStop(PictureInPictureStopOutcome)
  case failed(PictureInPictureFailure)
}
struct PictureInPictureCallbacks: Sendable {
  let event:
    @MainActor @Sendable (any PictureInPictureControlling, PictureInPictureControllerEvent) ->
      Void
  var isCurrent: @MainActor @Sendable () -> Bool = { true }
  var isInlinePresentationVisible: @MainActor @Sendable () -> Bool = { true }
  var seekMode: @MainActor @Sendable () -> RecordingSeekMode = { .approximate }
}
@MainActor protocol PictureInPictureControlling: AnyObject, Sendable {
  var possible: Bool { get }
  func start()
  func stop()
  func invalidate()
  func invalidatePlaybackState()
  func retire() async
  func setAutomaticStartEnabled(_ enabled: Bool)
  func setLifecycleState(_ state: PictureInPictureState)
  func waitForLifecycleTransition() async
}
extension PictureInPictureControlling {
  func setAutomaticStartEnabled(_ enabled: Bool) {}
  func setLifecycleState(_ state: PictureInPictureState) {}
  func waitForLifecycleTransition() async {}
}
@MainActor final class PictureInPictureLifecycle {
  private(set) var state: PictureInPictureState
  private(set) var operationRevision: UInt64
  private(set) var failure: PictureInPictureFailure?
  var inlinePresentationVisible = true
  var isPossible: Bool { controller?.possible == true && state != .stopping }
  var automaticallyStartsFromInline = false {
    didSet {
      if oldValue != automaticallyStartsFromInline {
        automaticArmed = automaticallyStartsFromInline
        controller?.setAutomaticStartEnabled(automaticArmed)
      }
    }
  }
  private var automaticArmed = false
  private var seekMode = RecordingSeekMode.approximate
  private let supported: Bool
  private let timeout: Duration
  private let factory:
    @MainActor @Sendable (PictureInPictureCallbacks) async throws -> any PictureInPictureControlling
  private let retire: @MainActor @Sendable () async -> Void
  private var incarnation: UUID?
  private var controller: (any PictureInPictureControlling)?
  private var startCompletion: CheckedContinuation<Void, Error>?
  private var stopCompletion: CheckedContinuation<Void, Never>?
  private var stopWaiters: [CheckedContinuation<Void, Never>] = []
  private var prepareTask: Task<Void, Never>?
  private var prepareCompletions: [CheckedContinuation<Void, Error>] = []
  private var timeoutTask: Task<Void, Never>?
  private var stoppingRequested = false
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
    state = supported ? .idle : .unavailable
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
    .init(
      state: state, operationRevision: operationRevision, isPossible: isPossible, failure: failure)
  }
  private func setState(_ state: PictureInPictureState, failure: PictureInPictureFailure? = nil) {
    self.state = state
    self.failure = failure
    controller?.setLifecycleState(state)
    for subscriber in subscribers.values { subscriber.yield(update) }
  }
  func prepare() async throws {
    guard supported else { throw PictureInPictureFailure.notSupported }
    guard !stoppingRequested, operationRevision < .max else {
      throw PictureInPictureFailure.notPossible
    }
    if controller != nil { return }
    guard prepareCompletions.count < 8 else { throw PictureInPictureFailure.resourceLimit }
    if state == .preparing {
      try await withCheckedThrowingContinuation { prepareCompletions.append($0) }
      return
    }
    operationRevision += 1
    let id = UUID()
    incarnation = id
    setState(.preparing)
    try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { continuation in
        prepareCompletions.append(continuation)
        armTimeout(id)
        prepareTask = Task { [self] in
          await retirement?.value
          guard incarnation == id else { return }
          let made: any PictureInPictureControlling
          do {
            made = try await factory(
              .init(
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
                },
                isInlinePresentationVisible: { [weak self] in
                  self?.inlinePresentationVisible == true
                },
                seekMode: { [weak self] in self?.seekMode ?? .approximate }))
          } catch {
            guard incarnation == id else { return }
            fail(error as? PictureInPictureFailure ?? .startFailed)
            return
          }
          guard incarnation == id, state == .preparing else {
            made.stop()
            made.invalidate()
            await made.retire()
            return
          }
          controller = made
          made.setAutomaticStartEnabled(automaticArmed)
          timeoutTask?.cancel()
          prepareTask = nil
          setState(.ready)
          finishPreparation(nil)
        }
      }
    } onCancel: {
      Task { @MainActor [weak self] in
        guard let self, self.incarnation == id else { return }
        self.fail(.cancelled)
      }
    }
  }
  private func finishPreparation(_ failure: PictureInPictureFailure?) {
    let completions = prepareCompletions
    prepareCompletions.removeAll()
    for completion in completions {
      if let failure { completion.resume(throwing: failure) } else { completion.resume() }
    }
  }
  func start(seekMode: RecordingSeekMode = .approximate) async throws {
    if state == .active { return }
    try await prepare()
    guard state == .ready, startCompletion == nil, let id = incarnation else {
      throw PictureInPictureFailure.notPossible
    }
    try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { continuation in
        self.seekMode = seekMode
        startCompletion = continuation
        armTimeout(id)
        beginIfPossible()
      }
    } onCancel: {
      Task { @MainActor [weak self] in
        guard let self, self.incarnation == id else { return }
        self.fail(.cancelled)
      }
    }
    await controller?.waitForLifecycleTransition()
    guard incarnation == id, state == .active else { throw PictureInPictureFailure.cancelled }
  }
  private func beginIfPossible() {
    guard state == .ready, startCompletion != nil, let controller, controller.possible else {
      return
    }
    setState(.starting)
    controller.start()
  }
  private func armTimeout(_ id: UUID) {
    timeoutTask?.cancel()
    timeoutTask = Task { [weak self, timeout] in
      try? await Task.sleep(for: timeout)
      guard !Task.isCancelled, let self, self.incarnation == id else { return }
      if self.stoppingRequested {
        self.finishStop()
        return
      }
      self.fail(self.state == .ready ? .notPossible : .timeout)
    }
  }
  private func receive(
    _ event: PictureInPictureControllerEvent, from sender: any PictureInPictureControlling,
    incarnation id: UUID
  ) {
    guard incarnation == id else {
      if case .didStart = event { sender.stop() }
      sender.invalidate()
      return
    }
    switch event {
    case .playbackEnded, .sourceInvalidated:
      // Retire synchronously so callbacks cannot rearm an ended source.
      sender.stop()
      retireController()
      finishStop()
      // Only an explicit stop or the OS close ends the automatic episode; the next
      // controller prepared for a replay follows the app's unchanged policy.
      automaticArmed = automaticallyStartsFromInline
    case .possibleChanged:
      beginIfPossible()
      for subscriber in subscribers.values { subscriber.yield(update) }
    case .willStart:
      guard !stoppingRequested, state == .starting || state == .ready && automaticArmed else {
        sender.stop()
        return
      }
      setState(.starting)
      armTimeout(id)
    case .didStart:
      guard !stoppingRequested, state == .starting || state == .ready && automaticArmed else {
        sender.stop()
        return
      }
      timeoutTask?.cancel()
      setState(.active)
      startCompletion?.resume()
      startCompletion = nil
    case .didStop(let outcome):
      guard state == .starting || state == .active || state == .stopping else { return }
      finishStop(outcome)
    case .failed(let failure):
      if stoppingRequested { finishStop() } else { fail(failure) }
    }
  }
  func stop() async {
    if stoppingRequested {
      guard stopWaiters.count < 8 else { return }
      await withCheckedContinuation { stopWaiters.append($0) }
      await controller?.waitForLifecycleTransition()
      return
    }
    automaticArmed = false
    controller?.setAutomaticStartEnabled(false)
    if state == .preparing {
      retireController()
      finishStop()
      await retirement?.value
      return
    }
    guard state == .active || state == .starting else { return }
    stoppingRequested = true
    if operationRevision < .max { operationRevision += 1 }
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    startCompletion = nil
    setState(.stopping)
    await withCheckedContinuation { continuation in
      stopCompletion = continuation
      if let id = incarnation { armTimeout(id) }
      controller?.stop()
    }
    await controller?.waitForLifecycleTransition()
  }
  func invalidate() async {
    automaticArmed = false
    controller?.setAutomaticStartEnabled(false)
    controller?.stop()
    retireController()
    finishStop()
    await retirement?.value
  }
  private func finishStop(_ outcome: PictureInPictureStopOutcome = .closed) {
    let preserveAutomatic = outcome == .returnedInline && !stoppingRequested
    seekMode = .approximate
    finishPreparation(.cancelled)
    stoppingRequested = false
    if !preserveAutomatic { automaticArmed = false }
    controller?.setAutomaticStartEnabled(automaticArmed)
    timeoutTask?.cancel()
    timeoutTask = nil
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    startCompletion = nil
    stopCompletion?.resume()
    stopCompletion = nil
    for waiter in stopWaiters { waiter.resume() }
    stopWaiters.removeAll()
    setState(supported ? (controller == nil ? .idle : .ready) : .unavailable)
  }
  func fail(_ failure: PictureInPictureFailure) {
    seekMode = .approximate
    automaticArmed = false
    controller?.setAutomaticStartEnabled(false)
    finishPreparation(failure)
    stoppingRequested = false
    timeoutTask?.cancel()
    timeoutTask = nil
    startCompletion?.resume(throwing: failure)
    startCompletion = nil
    stopCompletion?.resume()
    stopCompletion = nil
    for waiter in stopWaiters { waiter.resume() }
    stopWaiters.removeAll()
    controller?.stop()
    retireController()
    setState(.failed, failure: failure)
  }
  private func retireController() {
    incarnation = nil
    prepareTask?.cancel()
    prepareTask = nil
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
    for completion in prepareCompletions {
      completion.resume(throwing: PictureInPictureFailure.cancelled)
    }
    startCompletion?.resume(throwing: PictureInPictureFailure.cancelled)
    stopCompletion?.resume()
    for waiter in stopWaiters { waiter.resume() }
    for subscriber in subscribers.values { subscriber.finish() }
    let controller = controller
    let retire = retire
    Task { @MainActor in
      controller?.stop()
      controller?.invalidate()
      await controller?.retire()
      await retire()
    }
  }
}

enum PictureInPictureRange {
  static func make(hasContent: Bool, live: Bool, known: SeekTimeRange?, current: PlaybackTime)
    -> CMTimeRange
  {
    guard hasContent, current.valid else { return .invalid }
    // AVKit shows a loading spinner instead of the video for an invalid range, so
    // content whose span is unknown, or already passed, is open-ended like live.
    let unbounded = CMTimeRange(start: .zero, duration: .positiveInfinity)
    if live { return unbounded }
    guard let known, known.start.valid, known.end.valid,
      CMTimeCompare(known.end.cmTime, known.start.cmTime) > 0,
      CMTimeCompare(current.cmTime, known.start.cmTime) >= 0,
      CMTimeCompare(current.cmTime, known.end.cmTime) < 0
    else { return unbounded }
    let duration = CMTimeSubtract(known.end.cmTime, known.start.cmTime)
    guard duration.isNumeric, CMTimeCompare(duration, .zero) > 0 else { return unbounded }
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
  let deadline: ContinuousClock.Instant
  init(timeout: Duration = .seconds(5), handler: @escaping @MainActor @Sendable (Bool) -> Void) {
    self.handler = handler
    deadline = .now + timeout
    timer = Task { [weak self] in
      try? await Task.sleep(for: timeout)
      guard !Task.isCancelled else { return }
      self?.finish(false)
    }
  }
  var isPending: Bool { handler != nil }
  func finish(_ success: Bool) {
    let callback = handler
    handler = nil
    timer?.cancel()
    timer = nil
    // A success reported after the deadline is a timeout, even when the
    // timer task has not been scheduled yet.
    callback?(success && ContinuousClock.now < deadline)
  }
  deinit {
    timer?.cancel()
    let handler = handler
    Task { @MainActor in handler?(false) }
  }
}
@MainActor enum PictureInPictureRestoreBarrier {
  static func complete(
    _ completion: PictureInPictureCompletion,
    isCurrent: () -> Bool, restore: () async -> Bool, resumeInline: () async -> Bool
  ) async {
    guard completion.isPending, isCurrent() else {
      completion.finish(false)
      return
    }
    let restored = await restore()
    guard completion.isPending, restored, isCurrent() else {
      completion.finish(false)
      return
    }
    let resumed = await resumeInline()
    completion.finish(resumed && isCurrent())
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
  let epoch: UInt64
  let effectiveRate: Double
  let paused: Bool
  let ended: Bool
  let range: CMTimeRange
  let capabilityRevision: UInt64
  let failure: PictureInPictureFailure?
  let coherent: Bool
  let hasSource: Bool
  let submittedVideo: Bool
  let observedVideo: Bool
}

struct PictureInPictureSeekReceipt: Sendable {
  let sourceIncarnation: UInt64
  let generation: UInt64
  let epoch: UInt64
}
@MainActor enum PictureInPictureSeekBarrier {
  static func complete(
    _ receipt: PictureInPictureSeekReceipt?, completion: PictureInPictureCompletion,
    isCurrent: () -> Bool,
    snapshot: () async -> PictureInPicturePlaybackSnapshot,
    actualRate: () -> Double
  ) async {
    guard let receipt else {
      completion.finish(false)
      return
    }
    while completion.isPending, isCurrent(), !Task.isCancelled {
      let current = await snapshot()
      guard completion.isPending, isCurrent(), !Task.isCancelled else { break }
      guard current.hasSource, current.sourceIncarnation == receipt.sourceIncarnation else {
        break
      }
      if current.coherent {
        guard current.generation == receipt.generation, current.epoch == receipt.epoch,
          current.failure == nil
        else { break }
        if abs(actualRate() - current.effectiveRate) < 0.00001 {
          completion.finish(true)
          return
        }
      }
      do { try await Task.sleep(for: .milliseconds(20)) } catch { break }
    }
    completion.finish(false)
  }
}

#if os(iOS)
  import AVFoundation
  import AVKit
  import UIKit

  @MainActor public final class PictureInPictureAdapter {
    private let session: PlaybackSession
    private let sourceView: PictureInPictureSourceView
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
        session: session, sourceView: sourceView,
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
    public init(session: PlaybackSession, sourceView: PictureInPictureSourceView) {
      self.session = session
      self.sourceView = sourceView
    }
    public var state: PictureInPictureState { lifecycle.state }
    public var isPossible: Bool { lifecycle.isPossible }
    public var automaticallyStartsFromInline: Bool {
      get { lifecycle.automaticallyStartsFromInline }
      set { lifecycle.automaticallyStartsFromInline = newValue }
    }
    public func prepare() async throws {
      let initial = await session.pictureInPicturePlaybackSnapshot()
      guard initial.hasSource, !initial.ended else { throw PictureInPictureFailure.notPossible }
      guard initial.failure != .notSupported else { throw PictureInPictureFailure.notSupported }
      try await lifecycle.prepare()
      let current = await session.pictureInPicturePlaybackSnapshot()
      guard current.hasSource, !current.ended,
        current.sourceIncarnation == initial.sourceIncarnation
      else {
        await lifecycle.invalidate()
        throw PictureInPictureFailure.cancelled
      }
    }
    public func setInlinePresentationVisible(_ visible: Bool) async {
      lifecycle.inlinePresentationVisible = visible
      await session.setInlinePresentationVisible(visible)
      lifecycle.invalidatePlaybackState()
    }
    public func invalidate() async { await lifecycle.invalidate() }
    public func updates() -> AsyncStream<PictureInPictureUpdate> { lifecycle.updates() }
    public func start(seekMode: RecordingSeekMode = .approximate) async throws {
      let initial = await session.pictureInPicturePlaybackSnapshot()
      guard initial.hasSource, !initial.ended else {
        throw PictureInPictureFailure.notPossible
      }
      guard initial.failure != .notSupported else { throw PictureInPictureFailure.notSupported }
      let source = initial.sourceIncarnation
      try await lifecycle.start(seekMode: seekMode)
      let current = await session.pictureInPicturePlaybackSnapshot()
      guard current.hasSource, !current.ended, current.sourceIncarnation == source else {
        await lifecycle.invalidate()
        throw PictureInPictureFailure.cancelled
      }
    }
    public func stop() async { await lifecycle.stop() }
  }

  private final class PictureInPictureRestoreHandler: @unchecked Sendable {
    let handler: (Bool) -> Void
    init(_ handler: @escaping (Bool) -> Void) { self.handler = handler }
  }

  private final class PictureInPictureProbeNotifications: @unchecked Sendable {
    var values: [NSObjectProtocol] = []
    func removeAll() {
      for value in values { NotificationCenter.default.removeObserver(value) }
      values.removeAll()
    }
    deinit { removeAll() }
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
    private let sourceView: PictureInPictureSourceView
    private let layer = AVSampleBufferDisplayLayer()
    private var lastPossible = false
    nonisolated private let cache = PictureInPictureQueryCache()
    private var system: AVPictureInPictureController!
    private var possibleObservation: NSKeyValueObservation?
    private var monitor: Task<Void, Never>?
    private var cleanup: Task<Void, Never>?
    private var completions: [UUID: PictureInPictureCompletion] = [:]
    private var invalidated = false
    private var capabilityRevision: UInt64 = 0
    private var observationGate = PictureInPictureObservationGate()
    private var outputTask: Task<Void, Never>?
    private var lifecycleRevision: UInt64 = 0
    private var lifecycleState = PictureInPictureState.preparing
    private var automaticStartEnabled = false
    private var episode = PictureInPictureEpisode()
    private let traceEnabled = ProcessInfo.processInfo.environment["KIRINO_PIP_TRACE"] == "1"
    private let probeNotifications = PictureInPictureProbeNotifications()
    private var lastTrace: String?
    func waitForLifecycleTransition() async { await outputTask?.value }
    private lazy var bindingGate = PictureInPictureBindingGate { [weak self] event in
      Task { @MainActor [weak self] in
        guard let self, !self.invalidated else { return }
        switch event {
        case .changed: await self.refresh()
        case .ended: self.callbacks.event(self, .playbackEnded)
        case .invalidated: self.callbacks.event(self, .sourceInvalidated)
        }
      }
    }
    init(
      session: PlaybackSession, sourceView: PictureInPictureSourceView, sourceIncarnation: UInt64,
      callbacks: PictureInPictureCallbacks,
      restore: @escaping @MainActor @Sendable () async -> Bool
    ) {
      self.session = session
      self.sourceIncarnation = sourceIncarnation
      self.sourceView = sourceView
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
          self.traceReadiness("nativePossible")
          self.callbacks.event(self, .possibleChanged)
        }
      }
      probeNotifications.values.append(
        NotificationCenter.default.addObserver(
          forName: .AVSampleBufferDisplayLayerReadyForDisplayDidChange,
          object: layer, queue: .main
        ) { [weak self] _ in
          MainActor.assumeIsolated {
            guard let self, !self.invalidated, self.bindingGate.isValid,
              self.callbacks.isCurrent(), self.sourceView.isAttached(for: self.layer)
            else { return }
            self.traceReadiness(
              "layerReadyNotification",
              eventTime: Date().timeIntervalSince1970, force: true)
            Task { @MainActor [weak self] in await self?.refresh(notifyingPossible: true) }
          }
        })
      if traceEnabled {
        probeNotifications.values.append(
          NotificationCenter.default.addObserver(
            forName: UIScene.willDeactivateNotification, object: nil, queue: .main
          ) { [weak self] notification in
            let sceneID = (notification.object as? UIScene).map(ObjectIdentifier.init)
            MainActor.assumeIsolated {
              guard let self, !self.invalidated,
                let scene = self.sourceView.window?.windowScene,
                sceneID == ObjectIdentifier(scene)
              else { return }
              self.traceReadiness(
                "sceneWillDeactivateNotification",
                eventTime: Date().timeIntervalSince1970, force: true)
            }
          })
      }
    }
    func prepare() async throws {
      guard sourceView.host(layer) else { throw PictureInPictureFailure.notPossible }
      sourceView.geometryChanged = { [weak self] in
        guard let self, !self.invalidated, self.bindingGate.isValid else { return }
        self.traceReadiness("geometry")
        let possible = self.possible
        if possible != self.lastPossible {
          self.lastPossible = possible
          self.callbacks.event(self, .possibleChanged)
        }
      }
      try await session.connectPictureInPicture(
        VideoRendererHandle(layer.sampleBufferRenderer),
        binding: binding, sourceIncarnation: sourceIncarnation)
      guard callbacks.isCurrent(), !invalidated else {
        await session.disconnectPictureInPicture(binding: binding)
        throw PictureInPictureFailure.cancelled
      }
      guard await session.setPictureInPictureBindingGate(bindingGate, binding: binding) else {
        throw PictureInPictureFailure.cancelled
      }
      await refresh()
      guard callbacks.isCurrent(), !invalidated, bindingGate.isValid else {
        throw PictureInPictureFailure.cancelled
      }
    }
    func setAutomaticStartEnabled(_ enabled: Bool) {
      automaticStartEnabled = enabled
      system.canStartPictureInPictureAutomaticallyFromInline =
        enabled
        && !invalidated && bindingGate.isValid
      traceReadiness("automatic")
    }
    func setLifecycleState(_ state: PictureInPictureState) {
      lifecycleState = state
      traceReadiness("lifecycle")
      guard state != .stopping else { return }  // Keep PiP alive until the native didStop.
      lifecycleRevision &+= 1
      let revision = lifecycleRevision
      let prior = outputTask
      outputTask = Task { [weak self] in
        await prior?.value
        guard let self, revision == self.lifecycleRevision, !self.invalidated,
          self.bindingGate.isValid, self.callbacks.isCurrent()
        else { return }
        _ = await self.session.setPictureInPicturePresentation(
          state,
          binding: self.binding, sourceIncarnation: self.sourceIncarnation)
      }
      monitor?.cancel()
      monitor = nil
      if state == .starting || state == .active {
        monitor = Task { [weak self] in
          while !Task.isCancelled {
            guard let self else { return }
            await self.refresh()
            try? await Task.sleep(for: .milliseconds(20))
          }
        }
      }
    }
    private func refresh(notifyingPossible: Bool = false) async {
      let active = system.isPictureInPictureActive
      let snapshot = await session.pictureInPicturePlaybackSnapshot(observingVideo: active)
      guard !invalidated, bindingGate.isValid, callbacks.isCurrent() else { return }
      guard snapshot.hasSource, snapshot.sourceIncarnation == sourceIncarnation else {
        callbacks.event(self, .failed(.cancelled))
        return
      }
      guard snapshot.coherent else { return }
      if snapshot.ended {
        callbacks.event(self, .playbackEnded)
        return
      }
      if let failure = snapshot.failure {
        callbacks.event(self, .failed(failure))
        return
      }
      if let failure = observationGate.check(
        active: active, submitted: snapshot.submittedVideo, observed: snapshot.observedVideo)
      {
        callbacks.event(self, .failed(failure))
        return
      }
      capabilityRevision = snapshot.capabilityRevision
      if cache.update(paused: snapshot.paused, range: snapshot.range) {
        system.invalidatePlaybackState()
      }
      traceReadiness("refresh", effectiveRate: snapshot.effectiveRate)
      let ready = possible
      if ready != lastPossible || notifyingPossible {
        lastPossible = ready
        callbacks.event(self, .possibleChanged)
      }
    }
    private func traceReadiness(
      _ reason: String, effectiveRate: Double? = nil,
      eventTime: TimeInterval? = nil, force: Bool = false
    ) {
      guard traceEnabled else { return }
      let renderer = layer.sampleBufferRenderer
      let rate = effectiveRate.map { String($0) } ?? "unknown"
      let fields =
        "binding=\(binding) state=\(lifecycleState) systemPossible=\(system.isPictureInPicturePossible) layerReady=\(layer.isReadyForDisplay) sourceReady=\(sourceView.isReady(for: layer)) sourceBounds=\(sourceView.bounds) layerBounds=\(layer.bounds) nativeAutomatic=\(system.canStartPictureInPictureAutomaticallyFromInline) desiredAutomatic=\(automaticStartEnabled) paused=\(cache.paused) rangeValid=\(cache.range.isValid) timebaseRate=\(CMTimebaseGetRate(renderer.timebase)) effectiveRate=\(rate) rendererStatus=\(renderer.status.rawValue) requiresFlush=\(renderer.requiresFlushToResumeDecoding)"
      guard force || fields != lastTrace else { return }
      lastTrace = fields
      print(
        "[Kirino PiP Readiness] t=\(Date().timeIntervalSince1970) eventT=\(eventTime.map { String($0) } ?? "none") reason=\(reason) \(fields) timebaseClock=\(CMTimeGetSeconds(CMTimebaseGetTime(renderer.timebase))) \(sourceGeometryTrace())"
      )
    }
    private func sourceGeometryTrace() -> String {
      guard let window = sourceView.window else { return "sourceWindow=none" }
      let frame = sourceView.convert(sourceView.bounds, to: window)
      var clipped = frame.intersection(window.bounds)
      var hidden = false
      var alpha: CGFloat = 1
      var ancestor: UIView? = sourceView
      while let view = ancestor {
        hidden = hidden || view.isHidden
        alpha *= view.alpha
        if view.clipsToBounds {
          clipped = clipped.intersection(view.convert(view.bounds, to: window))
        }
        ancestor = view.superview
      }
      return
        "sourceWindowFrame=\(frame) windowBounds=\(window.bounds) sourceClippedFrame=\(clipped) ancestorHidden=\(hidden) ancestorAlpha=\(alpha)"
    }
    var possible: Bool {
      !invalidated && bindingGate.isValid && sourceView.isReady(for: layer)
        && layer.isReadyForDisplay && system.isPictureInPicturePossible
    }
    func start() {
      guard !invalidated, bindingGate.isValid, callbacks.isCurrent() else { return }
      episode.begin()
      traceReadiness("nativeStartRequested", force: true)
      system.startPictureInPicture()
    }
    func stop() { system.stopPictureInPicture() }
    func invalidatePlaybackState() {
      guard !invalidated else { return }
      system.invalidatePlaybackState()
      Task { [weak self] in await self?.refresh() }
    }
    func invalidate() {
      guard !invalidated else { return }
      invalidated = true
      episode.invalidate()
      system.canStartPictureInPictureAutomaticallyFromInline = false
      bindingGate.invalidate(.invalidated)
      lifecycleRevision &+= 1
      outputTask?.cancel()
      cache.invalidate()
      monitor?.cancel()
      monitor = nil
      possibleObservation = nil
      probeNotifications.removeAll()
      let pending = Array(completions.values)
      completions.removeAll()
      for completion in pending { completion.finish(false) }
      system.stopPictureInPicture()
      system.delegate = nil
      system.contentSource = nil
      sourceView.unhost(layer)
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
    private var canAcceptNativeStart: Bool {
      !invalidated && bindingGate.isValid && callbacks.isCurrent()
        && (lifecycleState == .starting || lifecycleState == .ready && automaticStartEnabled)
    }
    nonisolated func pictureInPictureControllerWillStartPictureInPicture(
      _ pictureInPictureController: AVPictureInPictureController
    ) {
      let eventTime = Date().timeIntervalSince1970
      Task { @MainActor [weak self] in
        guard let self else { return }
        guard self.bindingGate.isValid, !self.invalidated else {
          self.system.stopPictureInPicture()
          return
        }
        self.traceReadiness("willStart", eventTime: eventTime, force: true)
        self.episode.begin()
        self.callbacks.event(self, .willStart)
      }
    }
    nonisolated func pictureInPictureControllerDidStartPictureInPicture(
      _ pictureInPictureController: AVPictureInPictureController
    ) {
      let eventTime = Date().timeIntervalSince1970
      Task { @MainActor [weak self] in
        guard let self else { return }
        guard self.canAcceptNativeStart else {
          self.system.stopPictureInPicture()
          return
        }
        self.traceReadiness("didStart", eventTime: eventTime, force: true)
        self.episode.begin()
        let routed = await self.session.setPictureInPicturePresentation(
          .active,
          binding: self.binding, sourceIncarnation: self.sourceIncarnation)
        guard routed, self.canAcceptNativeStart else {
          self.system.stopPictureInPicture()
          return
        }
        self.callbacks.event(self, .didStart)
      }
    }
    nonisolated func pictureInPictureControllerDidStopPictureInPicture(
      _ pictureInPictureController: AVPictureInPictureController
    ) {
      Task { @MainActor [weak self] in
        guard let self else { return }
        let scene = self.sourceView.window?.windowScene
        let visibleInline =
          !self.invalidated && self.bindingGate.isValid
          && self.callbacks.isCurrent() && self.callbacks.isInlinePresentationVisible()
          && self.sourceView.isAttached(for: self.layer)
          && (scene?.activationState == .foregroundActive
            || scene?.activationState == .foregroundInactive)
        guard let outcome = self.episode.finish(returningToVisibleInline: visibleInline) else {
          return
        }
        self.callbacks.event(self, .didStop(outcome))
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
        guard lifecycleState == .starting || lifecycleState == .active else {
          once.finish(false)
          return
        }
        let result = await session.pictureInPictureSkip(
          skipInterval, sourceIncarnation: sourceIncarnation,
          capabilityRevision: capabilityRevision, seekMode: callbacks.seekMode())
        await PictureInPictureSeekBarrier.complete(
          result, completion: once,
          isCurrent: { !self.invalidated && self.callbacks.isCurrent() },
          snapshot: { await self.session.pictureInPicturePlaybackSnapshot() },
          actualRate: {
            CMTimebaseGetRate(self.layer.sampleBufferRenderer.timebase)
          })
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
        guard let episodeID = self.episode.id else {
          callback.handler(false)
          return
        }
        guard
          let once = completion({ [weak self] success in
            guard let self else {
              callback.handler(false)
              return
            }
            let current =
              !self.invalidated && self.bindingGate.isValid
              && self.callbacks.isCurrent() && self.episode.id == episodeID
            if success && current { self.episode.restoredInline(episode: episodeID) }
            callback.handler(success && current)
          })
        else { return }
        await PictureInPictureRestoreBarrier.complete(
          once,
          isCurrent: {
            !self.invalidated && self.bindingGate.isValid
              && self.callbacks.isCurrent()
          },
          restore: { await self.restore() },
          resumeInline: {
            guard self.sourceView.isReady(for: self.layer) else { return false }
            return await self.session.restoreInlinePresentation(
              binding: self.binding,
              sourceIncarnation: self.sourceIncarnation, deadline: once.deadline)
          })
      }
    }
    nonisolated func pictureInPictureController(
      _ pictureInPictureController: AVPictureInPictureController,
      didTransitionToRenderSize newRenderSize: CMVideoDimensions
    ) {}
  }
#endif
