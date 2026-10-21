// SPDX-License-Identifier: MPL-2.0
@testable import KirinoPlayer

@MainActor final class FakeAudioSession: AudioSessionAccess {
  private(set) var observerCount = 0
  private(set) var categoryWrites = 0, modeWrites = 0, activationWrites = 0
  private(set) var savedInterruption: (@Sendable (AudioSessionSignal) -> Void)?
  var supportsMultichannelContent = false
  var failNextDeclaration = false
  private(set) var multichannelWrites = 0
  private(set) var routeObserverCount = 0
  private var routeHandler: (@Sendable (AudioRouteSnapshot) -> Void)?
  nonisolated let routes = AudioRouteCache(
    AudioRouteSnapshot(
      revision: 0, reason: 0,
      outputPorts: ["Speaker"], previousOutputPorts: nil, outputChannels: 2,
      sampleRate: 48000, spatialAudioEnabled: false))
  var routeSnapshot: @Sendable () -> AudioRouteSnapshot? { { [routes] in routes.snapshot } }
  func setSupportsMultichannelContent(_ enabled: Bool) throws {
    multichannelWrites += 1
    if failNextDeclaration {
      failNextDeclaration = false
      throw FakeAudioSessionFailure.declaration
    }
    supportsMultichannelContent = enabled
  }
  func observeRoutes(_ handler: @escaping @Sendable (AudioRouteSnapshot) -> Void)
    -> AudioSessionSubscription
  {
    routeObserverCount += 1
    routeHandler = handler
    return AudioSessionSubscription { [weak self] in
      self?.routeObserverCount -= 1
      self?.routeHandler = nil
    }
  }
  func sendRoute(_ route: AudioRouteSnapshot) {
    routes.update(route)
    routeHandler?(route)
  }
  private var interruption: (@Sendable (AudioSessionSignal) -> Void)?
  func observeInterruptions(_ handler: @escaping @Sendable (AudioSessionSignal) -> Void)
    -> AudioSessionSubscription
  {
    observerCount += 1
    interruption = handler
    savedInterruption = handler
    return AudioSessionSubscription { [weak self] in
      self?.observerCount -= 1
      self?.interruption = nil
    }
  }
  func send(_ signal: AudioSessionSignal) { interruption?(signal) }
}

private enum FakeAudioSessionFailure: Error { case declaration }
