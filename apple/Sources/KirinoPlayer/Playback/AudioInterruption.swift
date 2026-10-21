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
public enum AudioSpatializationPolicy: Sendable, Equatable { case disabled, multichannel }
public enum AudioMultichannelDeclaration: Sendable, Equatable {
  case unobserved
  case declared(Bool)
  case failed
}
public struct AudioRouteSnapshot: Sendable, Equatable {
  public let revision: UInt64
  public let reason: UInt
  public let outputPorts: [String]
  public let previousOutputPorts: [String]?
  public let outputChannels: Int
  public let sampleRate: Double
  public let spatialAudioEnabled: Bool
  private let outputUIDs: [String]
  init(
    revision: UInt64, reason: UInt, outputPorts: [String], previousOutputPorts: [String]?,
    outputChannels: Int, sampleRate: Double, spatialAudioEnabled: Bool,
    outputUIDs: [String] = []
  ) {
    self.revision = revision
    self.reason = reason
    self.outputPorts = outputPorts
    self.previousOutputPorts = previousOutputPorts
    self.outputChannels = outputChannels
    self.sampleRate = sampleRate
    self.spatialAudioEnabled = spatialAudioEnabled
    self.outputUIDs = outputUIDs
  }
  func revised(_ revision: UInt64) -> Self {
    Self(
      revision: revision, reason: reason, outputPorts: outputPorts,
      previousOutputPorts: previousOutputPorts, outputChannels: outputChannels,
      sampleRate: sampleRate, spatialAudioEnabled: spatialAudioEnabled, outputUIDs: outputUIDs
    )
  }
  func fillingMetadata(from previous: Self) -> Self {
    Self(
      revision: revision, reason: reason == 0 ? previous.reason : reason,
      outputPorts: outputPorts,
      previousOutputPorts: previousOutputPorts ?? previous.previousOutputPorts,
      outputChannels: outputChannels, sampleRate: sampleRate,
      spatialAudioEnabled: spatialAudioEnabled, outputUIDs: outputUIDs)
  }
  func sameOutput(as other: Self) -> Bool {
    outputPorts == other.outputPorts && outputChannels == other.outputChannels
      && sampleRate == other.sampleRate && spatialAudioEnabled == other.spatialAudioEnabled
      && outputUIDs == other.outputUIDs
  }
}
final class AudioRouteCache: @unchecked Sendable {
  private let lock = NSLock()
  private var value: AudioRouteSnapshot
  init(_ value: AudioRouteSnapshot) { self.value = value }
  var snapshot: AudioRouteSnapshot { lock.withLock { value } }
  func update(_ value: AudioRouteSnapshot) { lock.withLock { self.value = value } }
}
final class AudioDeclarationState: @unchecked Sendable {
  private let lock = NSLock()
  private var value = AudioMultichannelDeclaration.unobserved
  var snapshot: AudioMultichannelDeclaration { lock.withLock { value } }
  func update(_ value: AudioMultichannelDeclaration) { lock.withLock { self.value = value } }
}
struct AudioRouteCoordinator {
  var snapshot: AudioRouteSnapshot?
  var accepted = true
  var pending: UUID?
  var recovery: Task<Bool, Never>?
  var recoveryGeneration: UInt64 = 0
  var recoveryEpoch: UInt64 = 0
  var resumeOperation: UInt64 = 0
  var resumePlaying = false
  var blocksOutput: Bool { pending != nil || !accepted }
  mutating func invalidate() {
    pending = nil
    recovery?.cancel()
    recovery = nil
    resumePlaying = false
  }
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
  public let route: AudioRouteSnapshot?
  public let routeAccepted: Bool
  public let inputLayout: TrackAudioMetadata.Layout
  public let multichannelDeclaration: AudioMultichannelDeclaration
  public let spatializationPolicy: AudioSpatializationPolicy
  func inactive() -> Self {
    Self(
      state: .inactive, shouldResume: false, policy: policy, canResume: false,
      suppression: nil, sourceID: sourceID, userOperationRevision: userOperationRevision,
      routeRevision: routeRevision, wasSuspended: wasSuspended, route: route,
      routeAccepted: routeAccepted,
      inputLayout: inputLayout, multichannelDeclaration: multichannelDeclaration,
      spatializationPolicy: spatializationPolicy)
  }
}
enum AudioSessionSignal: Sendable, Equatable {
  case began(wasSuspended: Bool)
  case ended(shouldResume: Bool)
  case routeChanged(AudioRouteSnapshot, reevaluate: Bool = false)
}
struct AudioSessionEvent: Sendable {
  let observer: UUID
  let sourceIncarnation: UInt64
  let signal: AudioSessionSignal
}
final class AudioSessionObservationScope: @unchecked Sendable {
  let observer: UUID
  private let lock = NSLock()
  private var valid = true
  private var source: UInt64 = 0
  private var routeRevision: UInt64 = 0
  init(observer: UUID) { self.observer = observer }
  var isValid: Bool { lock.withLock { valid } }
  func update(source: UInt64) { lock.withLock { self.source = source } }
  func invalidate() { lock.withLock { valid = false } }
  func event(_ signal: AudioSessionSignal) -> AudioSessionEvent? {
    lock.withLock {
      guard valid else { return nil }
      var signal = signal
      if case .routeChanged(let route, let reevaluate) = signal {
        guard routeRevision < .max else { return nil }
        routeRevision += 1
        signal = .routeChanged(route.revised(routeRevision), reevaluate: reevaluate)
      }
      return AudioSessionEvent(observer: observer, sourceIncarnation: source, signal: signal)
    }
  }

}
struct AudioSessionRegistration: Sendable {
  let scope: AudioSessionObservationScope
  let policy: AudioInterruptionPolicy
  let prepareForResume: @Sendable () async -> Bool
  let emit: @Sendable (AudioSessionUpdate) -> Void
  let routeSnapshot: @Sendable () -> AudioRouteSnapshot?
  let acceptRoute: @Sendable (AudioRouteSnapshot) async -> Bool
  let declaration: AudioDeclarationState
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
