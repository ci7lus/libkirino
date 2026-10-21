// SPDX-License-Identifier: MPL-2.0
import Foundation

public enum AudioInterruptionPolicy: Sendable, Equatable { case manual, resumeIfUnchanged }
public enum AudioInterruptionState: Sendable, Equatable {
  case inactive, suspending, suspended, resumable
}
public enum AudioResumeSuppression: Sendable, Equatable {
  case manualPolicy, noPlayingIntent, userOperationChanged, sourceChanged, routeRejected,
    activationFailed, systemDenied
}
public struct AudioSessionUpdate: Sendable, Equatable {
  public let state: AudioInterruptionState
  public let shouldResume: Bool
  public let policy: AudioInterruptionPolicy
  public let canResume: Bool
  public let suppression: AudioResumeSuppression?
  public let sourceID: PlaybackSourceID?
  public let userOperationRevision: UInt64
  public let routeRevision: UInt64
  public let wasSuspended: Bool
  func inactive() -> Self {
    Self(
      state: .inactive, shouldResume: false, policy: policy, canResume: false,
      suppression: nil, sourceID: sourceID, userOperationRevision: userOperationRevision,
      routeRevision: routeRevision, wasSuspended: wasSuspended)
  }
}
enum AudioInterruptionSignal: Sendable, Equatable {
  case began(wasSuspended: Bool)
  case ended(shouldResume: Bool)
}
struct AudioSessionEvent: Sendable {
  let observer: UUID
  let sourceIncarnation: UInt64
  let signal: AudioInterruptionSignal
}
final class AudioSessionObservationScope: @unchecked Sendable {
  let observer: UUID
  private let lock = NSLock()
  private var valid = true
  private var source: UInt64 = 0
  init(observer: UUID) { self.observer = observer }
  var isValid: Bool { lock.withLock { valid } }
  func update(source: UInt64) { lock.withLock { self.source = source } }
  func invalidate() { lock.withLock { valid = false } }
  func event(_ signal: AudioInterruptionSignal) -> AudioSessionEvent? {
    lock.withLock {
      valid
        ? AudioSessionEvent(observer: observer, sourceIncarnation: source, signal: signal)
        : nil
    }
  }
}
struct AudioSessionRegistration: Sendable {
  let scope: AudioSessionObservationScope
  let policy: AudioInterruptionPolicy
  let prepareForResume: @Sendable () async -> Bool
  let emit: @Sendable (AudioSessionUpdate) -> Void
}
struct AudioInterruptionCoordinator {
  struct Episode {
    let token: UUID
    let source, operation: UInt64
    let wasPlaying: Bool
    var userChanged = false
    var endSeen = false
    var pendingEnd: Bool?
  }
  var state = AudioInterruptionState.inactive
  var episode: Episode?
  var shouldResume = false
  var wasSuspended = false
  var suppression: AudioResumeSuppression?
  var canResume = false
  var blocksOutput: Bool { state == .suspending || state == .suspended }
  mutating func userOperation() {
    if state != .inactive { episode?.userChanged = true }
  }
  mutating func begin(source: UInt64, operation: UInt64, wasPlaying: Bool, wasSuspended: Bool)
    -> UUID?
  {
    if blocksOutput, episode?.source == source { return nil }
    let token = UUID()
    episode = Episode(
      token: token, source: source, operation: operation, wasPlaying: wasPlaying)
    state = .suspending
    shouldResume = false
    self.wasSuspended = wasSuspended
    suppression = nil
    canResume = false
    return token
  }
  mutating func end(_ shouldResume: Bool) -> Bool {
    guard blocksOutput, episode != nil, episode?.endSeen == false else { return false }
    episode?.endSeen = true
    self.shouldResume = shouldResume
    if state == .suspending {
      episode?.pendingEnd = shouldResume
      return false
    }
    state = .resumable
    return true
  }
  mutating func suspended(_ token: UUID) -> Bool {
    guard episode?.token == token, state == .suspending else { return false }
    state = .suspended
    if episode?.pendingEnd != nil {
      state = .resumable
      return true
    }
    return false
  }
  func denial(
    policy: AudioInterruptionPolicy, source: UInt64, operation: UInt64,
    playingIntent: Bool, routeAccepted: Bool = true
  ) -> AudioResumeSuppression? {
    guard let episode else { return .noPlayingIntent }
    if source != episode.source { return .sourceChanged }
    if episode.userChanged || operation != episode.operation { return .userOperationChanged }
    if !episode.wasPlaying || !playingIntent { return .noPlayingIntent }
    if policy == .manual { return .manualPolicy }
    if !shouldResume { return .systemDenied }
    if !routeAccepted { return .routeRejected }
    return nil
  }
}
