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
  func observeInterruptions(_ handler: @escaping @Sendable (AudioInterruptionSignal) -> Void)
    -> AudioSessionSubscription
}
@MainActor final class AudioSessionObservation {
  private let session: PlaybackSession
  private let audioSession: any AudioSessionAccess
  let policy: AudioInterruptionPolicy
  var prepareForResume: (@MainActor @Sendable () async -> Bool)?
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
          }))
      guard self.scope?.observer == scope.observer, !Task.isCancelled else {
        await session.unregisterAudioSession(scope.observer)
        return
      }
      subscription = audioSession.observeInterruptions { [session, scope] signal in
        guard let event = scope.event(signal) else { return }
        Task { await session.handleAudioSessionEvent(event) }
      }
    }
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
    let session = session
    Task { @MainActor in
      subscription?.cancel()
      if let scope { await session.unregisterAudioSession(scope.observer) }
    }
  }
}

#if os(iOS)
  import AVFAudio

  @MainActor private final class SystemAudioSession: AudioSessionAccess {
    let session: AVAudioSession
    init(_ session: AVAudioSession) { self.session = session }
    func observeInterruptions(_ handler: @escaping @Sendable (AudioInterruptionSignal) -> Void)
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
