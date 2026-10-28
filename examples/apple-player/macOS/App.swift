// SPDX-License-Identifier: MPL-2.0
import SwiftUI

@main struct KirinoExample: App {
  #if DEBUG
    @NSApplicationDelegateAdaptor(PlaybackDiagnosticAppDelegate.self) private var diagnosticDelegate
  #endif
  init() { DevelopmentCheck.runIfRequested() }
  var body: some Scene { WindowGroup { PlayerView().frame(minWidth: 640, minHeight: 480) } }
}

#if DEBUG
  @MainActor final class PlaybackDiagnosticAppDelegate: NSObject, NSApplicationDelegate {
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
      let sink = PlaybackDiagnosticLog.shared
      sink.offer(.init(kind: .close))
      Task {
        await sink.finish(deadline: .milliseconds(200))
        sender.reply(toApplicationShouldTerminate: true)
      }
      return .terminateLater
    }
  }
#endif
