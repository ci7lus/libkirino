// SPDX-License-Identifier: MPL-2.0
import Darwin
import KirinoPlayer
import MachO
import SwiftUI

enum DevelopmentCheck {
  @MainActor static func runIfRequested() {
    let fixture: URL
    if let path = ProcessInfo.processInfo.environment["KIRINO_CONSUMER_CHECK"] {
      fixture = URL(fileURLWithPath: path)
    } else if CommandLine.arguments.contains("--dependency-check") {
      fixture = URL.documentsDirectory.appending(path: "validation.ts")
    } else {
      return
    }
    Task { @MainActor in
      do {
        let session = await PlaybackSession()
        let catalog = try await session.prepare(.file(fixture))
        await session.stop()
        guard let symbol = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "av_version_info")
        else {
          exit(2)
        }
        let version = unsafeBitCast(
          symbol, to: (@convention(c) () -> UnsafePointer<CChar>).self)
        let frameworks = Bundle.main.privateFrameworksURL!.path
        for index in 0..<_dyld_image_count() {
          guard let name = _dyld_get_image_name(index) else { continue }
          let path = String(cString: name)
          if path.hasPrefix(frameworks + "/") {
            print("consumer embedded=\(URL(fileURLWithPath: path).lastPathComponent)")
          }
        }
        print(
          "consumer tracks=\(catalog.tracks.count) ffmpeg=\(String(cString: version()))")
        fflush(stdout)
        exit(catalog.tracks.isEmpty ? 3 : 0)
      } catch {
        print("consumer failed: \(error)")
        fflush(stdout)
        exit(1)
      }
    }
  }
}
