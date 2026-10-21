// SPDX-License-Identifier: MPL-2.0
@testable import KirinoPlayer

@MainActor final class FakeAudioSession: AudioSessionAccess {
  private(set) var observerCount = 0
  private(set) var categoryWrites = 0, modeWrites = 0, activationWrites = 0
  private(set) var savedInterruption: (@Sendable (AudioInterruptionSignal) -> Void)?
  private var interruption: (@Sendable (AudioInterruptionSignal) -> Void)?
  func observeInterruptions(_ handler: @escaping @Sendable (AudioInterruptionSignal) -> Void)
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
  func send(_ signal: AudioInterruptionSignal) { interruption?(signal) }
}
