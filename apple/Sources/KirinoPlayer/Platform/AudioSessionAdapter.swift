// SPDX-License-Identifier: MPL-2.0
import Foundation

@MainActor final class AudioSessionSubscription {
  private var handler: (@MainActor @Sendable () -> Void)?
  init(_ handler: @escaping @MainActor @Sendable () -> Void) { self.handler = handler }
  func cancel() {
    let handler = handler
    self.handler = nil
    handler?()
  }
  deinit {
    let handler = handler
    Task { @MainActor in handler?() }
  }
}
@MainActor protocol AudioSessionAccess: AnyObject {
  var supportsMultichannelContent: Bool { get }
  func setSupportsMultichannelContent(_ enabled: Bool) throws
  var routeSnapshot: @Sendable () -> AudioRouteSnapshot? { get }
  func observeRoutes(_ handler: @escaping @Sendable (AudioRouteSnapshot) -> Void)
    -> AudioSessionSubscription
  func observeInterruptions(_ handler: @escaping @Sendable (AudioSessionSignal) -> Void)
    -> AudioSessionSubscription
}
@MainActor final class AudioSessionObservation {
  private let session: PlaybackSession
  private let audioSession: any AudioSessionAccess
  let policy: AudioInterruptionPolicy
  var prepareForResume: (@MainActor @Sendable () async -> Bool)?
  private let declaration = AudioDeclarationState()
  var multichannelDeclaration: AudioMultichannelDeclaration { declaration.snapshot }
  var acceptRoute: (@MainActor @Sendable (AudioRouteSnapshot) async -> Bool)? {
    didSet {
      if latest?.routeAccepted == false { reevaluateRoute() }
    }
  }
  private var routeSubscription: AudioSessionSubscription?
  private var scope: AudioSessionObservationScope?
  private var setup: Task<Void, Never>?
  private var subscription: AudioSessionSubscription?
  private(set) var latest: AudioSessionUpdate?
  private var subscribers: [UUID: AsyncStream<AudioSessionUpdate>.Continuation] = [:]
  init(
    session: PlaybackSession, audioSession: any AudioSessionAccess,
    policy: AudioInterruptionPolicy = .manual
  ) {
    self.session = session
    self.audioSession = audioSession
    self.policy = policy
  }
  func startObserving() {
    guard scope == nil else { return }
    let scope = AudioSessionObservationScope(observer: UUID())
    self.scope = scope
    setup = Task { [weak self, session, policy] in
      guard let self, self.scope?.observer == scope.observer, !Task.isCancelled else {
        return
      }
      await session.registerAudioSession(
        AudioSessionRegistration(
          scope: scope, policy: policy,
          prepareForResume: { [weak self] in await self?.activate() ?? false },
          emit: { [weak self] update in
            Task { @MainActor in
              guard self?.scope?.observer == scope.observer else { return }
              self?.publish(update)
            }
          }, routeSnapshot: audioSession.routeSnapshot,
          acceptRoute: { [weak self] route in await self?.evaluateRoute(route) ?? false },
          declaration: declaration))
      guard self.scope?.observer == scope.observer, scope.isValid, !Task.isCancelled else {
        await session.unregisterAudioSession(scope.observer)
        return
      }
      routeSubscription = audioSession.observeRoutes { [session, scope] route in
        guard let event = scope.event(.routeChanged(route)) else { return }
        Task { await session.handleAudioSessionEvent(event) }
      }
      subscription = audioSession.observeInterruptions { [session, scope] signal in
        guard let event = scope.event(signal) else { return }
        Task { await session.handleAudioSessionEvent(event) }
      }
    }
  }
  private func evaluateRoute(_ route: AudioRouteSnapshot) async -> Bool {
    await acceptRoute?(route) ?? true
  }
  private func reevaluateRoute() {
    guard let scope, let route = audioSession.routeSnapshot(),
      let event = scope.event(.routeChanged(route, reevaluate: true))
    else { return }
    Task { [session] in await session.handleAudioSessionEvent(event) }
  }
  func configureMultichannel(_ enabled: Bool) throws {
    do {
      if audioSession.supportsMultichannelContent != enabled {
        try audioSession.setSupportsMultichannelContent(enabled)
      }
      guard audioSession.supportsMultichannelContent == enabled else {
        throw PlaybackFailure.failed(code: -1)
      }
      declaration.update(.declared(enabled))
    } catch {
      declaration.update(.failed)
      notifyDeclaration()
      throw error
    }
    notifyDeclaration()
  }
  private func notifyDeclaration() {
    guard let scope else { return }
    Task { [session] in await session.audioDeclarationChanged(scope.observer) }
  }
  private func activate() async -> Bool { await prepareForResume?() ?? false }
  func stopObserving() {
    guard let old = scope else { return }
    scope = nil
    old.invalidate()
    setup?.cancel()
    setup = nil
    subscription?.cancel()
    subscription = nil
    routeSubscription?.cancel()
    routeSubscription = nil
    if let latest { publish(latest.inactive()) }
    Task { [session] in await session.unregisterAudioSession(old.observer) }
  }
  func updates() -> AsyncStream<AudioSessionUpdate> {
    let pair = AsyncStream.makeStream(
      of: AudioSessionUpdate.self, bufferingPolicy: .bufferingNewest(1))
    guard subscribers.count < 8 else {
      pair.continuation.finish()
      return pair.stream
    }
    let id = UUID()
    subscribers[id] = pair.continuation
    if let latest { pair.continuation.yield(latest) }
    pair.continuation.onTermination = { [weak self] _ in
      Task { @MainActor in self?.subscribers[id] = nil }
    }
    return pair.stream
  }
  private func publish(_ value: AudioSessionUpdate) {
    latest = value
    for subscriber in subscribers.values { subscriber.yield(value) }
  }
  deinit {
    scope?.invalidate()
    setup?.cancel()
    for subscriber in subscribers.values { subscriber.finish() }
    let scope = scope
    let subscription = subscription
    let routeSubscription = routeSubscription
    let session = session
    Task { @MainActor in
      subscription?.cancel()
      routeSubscription?.cancel()
      if let scope { await session.unregisterAudioSession(scope.observer) }
    }
  }
}

#if os(iOS)
  import AVFAudio

  private final class SystemAudioRouteReader: Sendable {
    private let session: AVAudioSession
    init(_ session: AVAudioSession) { self.session = session }
    func snapshot(reason: UInt = 0, previous: [String]? = nil) -> AudioRouteSnapshot {
      let outputs = session.currentRoute.outputs
      return AudioRouteSnapshot(
        revision: 0, reason: reason,
        outputPorts: outputs.map { $0.portType.rawValue }, previousOutputPorts: previous,
        outputChannels: session.outputNumberOfChannels, sampleRate: session.sampleRate,
        spatialAudioEnabled: outputs.contains { $0.isSpatialAudioEnabled },
        outputUIDs: outputs.map(\.uid))
    }
  }
  @MainActor private final class SystemAudioSession: AudioSessionAccess {
    let session: AVAudioSession
    private let reader: SystemAudioRouteReader
    init(_ session: AVAudioSession) {
      self.session = session
      reader = SystemAudioRouteReader(session)
    }
    var supportsMultichannelContent: Bool { session.supportsMultichannelContent }
    func setSupportsMultichannelContent(_ enabled: Bool) throws {
      try session.setSupportsMultichannelContent(enabled)
    }
    var routeSnapshot: @Sendable () -> AudioRouteSnapshot? { { [reader] in reader.snapshot() } }
    func observeRoutes(_ handler: @escaping @Sendable (AudioRouteSnapshot) -> Void)
      -> AudioSessionSubscription
    {
      let center = NotificationCenter.default
      let token = center.addObserver(
        forName: AVAudioSession.routeChangeNotification,
        object: session, queue: nil
      ) { [reader] notification in
        let reason =
          notification.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt ?? 0
        let previous =
          (notification.userInfo?[AVAudioSessionRouteChangePreviousRouteKey]
          as? AVAudioSessionRouteDescription)?.outputs.map { $0.portType.rawValue }
        handler(reader.snapshot(reason: reason, previous: previous))
      }
      return AudioSessionSubscription { center.removeObserver(token) }
    }
    func observeInterruptions(_ handler: @escaping @Sendable (AudioSessionSignal) -> Void)
      -> AudioSessionSubscription
    {
      let center = NotificationCenter.default
      let token = center.addObserver(
        forName: AVAudioSession.interruptionNotification,
        object: session, queue: nil
      ) { notification in
        guard let raw = notification.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
          let type = AVAudioSession.InterruptionType(rawValue: raw)
        else { return }
        switch type {
        case .began:
          handler(
            .began(
              wasSuspended: (notification.userInfo?[
                AVAudioSessionInterruptionWasSuspendedKey] as? Bool) ?? false))
        case .ended:
          let options =
            notification.userInfo?[AVAudioSessionInterruptionOptionKey] as? UInt ?? 0
          handler(
            .ended(
              shouldResume: AVAudioSession.InterruptionOptions(rawValue: options)
                .contains(.shouldResume)))
        @unknown default: break
        }
      }
      return AudioSessionSubscription { center.removeObserver(token) }
    }
  }
  @MainActor public final class AudioSessionAdapter {
    private let observation: AudioSessionObservation
    public var acceptRoute: (@MainActor @Sendable (AudioRouteSnapshot) async -> Bool)? {
      get { observation.acceptRoute }
      set { observation.acceptRoute = newValue }
    }
    public func configureMultichannel(_ enabled: Bool) throws {
      try observation.configureMultichannel(enabled)
    }
    public var prepareForResume: (@MainActor @Sendable () async -> Bool)? {
      get { observation.prepareForResume }
      set { observation.prepareForResume = newValue }
    }
    public init(
      session: PlaybackSession, audioSession: AVAudioSession,
      policy: AudioInterruptionPolicy = .manual
    ) {
      observation = AudioSessionObservation(
        session: session, audioSession: SystemAudioSession(audioSession), policy: policy)
    }
    public func startObserving() { observation.startObserving() }
    public func stopObserving() { observation.stopObserving() }
    public func updates() -> AsyncStream<AudioSessionUpdate> { observation.updates() }
  }
#endif
