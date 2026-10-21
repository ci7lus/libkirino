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
  static func restoreWindow() async -> Bool {
    if UIApplication.shared.applicationState == .active { return true }
    UIApplication.shared.requestSceneSessionActivation(nil, userActivity: nil, options: nil)
    let deadline = ContinuousClock.now + .seconds(3)
    while UIApplication.shared.applicationState != .active, ContinuousClock.now < deadline {
      try? await Task.sleep(for: .milliseconds(50))
    }
    return UIApplication.shared.applicationState == .active
  }
}
