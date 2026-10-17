// SPDX-License-Identifier: MPL-2.0
import SwiftUI

@main struct KirinoExample: App {
  init() { DevelopmentCheck.runIfRequested() }
  var body: some Scene { WindowGroup { PlayerView().frame(minWidth: 640, minHeight: 480) } }
}
