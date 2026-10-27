// SPDX-License-Identifier: MPL-2.0
import AVFoundation
import SwiftUI
import UIKit

@main struct KirinoExample: App {
  init() { DevelopmentCheck.runIfRequested() }
  var body: some Scene { WindowGroup { PlayerView() } }
}

@MainActor enum SampleAudioSession {
  static var session: AVAudioSession { .sharedInstance() }
  static func activate() throws {
    try session.setCategory(.playback, mode: .moviePlayback)
    try session.setActive(true)
  }
  static func restoreWindow(sourceView: UIView) async -> Bool {
    guard let scene = sourceView.window?.windowScene else { return false }
    if scene.activationState != .foregroundActive {
      UIApplication.shared.requestSceneSessionActivation(
        scene.session, userActivity: nil, options: nil)
    }
    let deadline = ContinuousClock.now + .seconds(3)
    while scene.activationState != .foregroundActive, ContinuousClock.now < deadline {
      do { try await Task.sleep(for: .milliseconds(50)) } catch { return false }
    }
    sourceView.superview?.layoutIfNeeded()
    return sourceView.window?.windowScene === scene
      && scene.activationState == .foregroundActive
      && sourceView.bounds.width > 0 && sourceView.bounds.height > 0
  }
}
