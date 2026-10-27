// SPDX-License-Identifier: MPL-2.0
@testable import KirinoPlayer

@MainActor final class FakePictureInPictureController: PictureInPictureControlling {
  let callbacks: PictureInPictureCallbacks
  var possible = true
  private(set) var starts = 0, stops = 0
  private(set) var invalidated = false
  private(set) var retired = false
  private(set) var automaticStartEnabled = false
  init(_ callbacks: PictureInPictureCallbacks) { self.callbacks = callbacks }
  func start() { starts += 1 }
  func stop() { stops += 1 }
  func invalidate() { invalidated = true }
  func invalidatePlaybackState() {}
  func retire() async { retired = true }
  func didStart() { callbacks.event(self, .didStart) }
  func setAutomaticStartEnabled(_ enabled: Bool) { automaticStartEnabled = enabled }
  func didStop(_ outcome: PictureInPictureStopOutcome = .closed) {
    callbacks.event(self, .didStop(outcome))
  }
  func fail() { callbacks.event(self, .failed(.startFailed)) }
}
@MainActor final class FakePictureInPictureFactory {
  var possible = true
  private(set) var controllers: [FakePictureInPictureController] = []
  func make(_ callbacks: PictureInPictureCallbacks) -> any PictureInPictureControlling {
    let controller = FakePictureInPictureController(callbacks)
    controller.possible = possible
    controllers.append(controller)
    return controller
  }
}
