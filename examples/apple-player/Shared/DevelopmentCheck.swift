// SPDX-License-Identifier: MPL-2.0
import CryptoKit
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
        if let text = ProcessInfo.processInfo.environment["KIRINO_CONSUMER_MINIMUM_VIDEO_HEIGHT"] {
          guard let height = Int(text) else { exit(2) }
          try await session.setMinimumVideoHeight(height)
        }
        await session.setMuted(true)
        await session.setBroadcastRequest(
          .init(information: [.catalog, .resources, .events]))
        let catalog = try await session.prepare(PlaybackSourceContext(.file(fixture)))
        try await session.play()
        var resourceCount = 0
        var bodyByteCounts: [Int] = []
        var bodyHashes: [String] = []
        var moduleReceipts: [[String: Any]] = []
        var acquired: Set<BroadcastModuleKey> = []
        let seconds =
          ProcessInfo.processInfo.environment["KIRINO_BROADCAST_CHECK_SECONDS"]
          .flatMap(Double.init) ?? 2
        guard seconds.isFinite, seconds > 0, seconds <= 20 else { exit(2) }
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
          if let snapshot = try? await session.broadcastSnapshot() {
            resourceCount = snapshot.modules.reduce(0) { $0 + $1.resources.count }
            for module in snapshot.modules where !acquired.contains(module.key) {
              guard
                let owner = try? await session.module(
                  module.key, timeout: .milliseconds(50))
              else { continue }
              var hashes: [String] = []
              for resource in owner.resources {
                let body = try resource.copyBody()
                bodyByteCounts.append(body.count)
                let hash = SHA256.hash(data: body).map {
                  String(format: "%02x", $0)
                }.joined()
                bodyHashes.append(hash)
                hashes.append(hash)
              }
              let key = owner.key
              moduleReceipts.append([
                "moduleID": key.moduleID, "pid": key.pid,
                "componentTag": key.componentTag, "version": key.wireVersion,
                "downloadID": key.downloadID, "transactionID": key.transactionID,
                "bodyHashes": hashes,
              ])
              acquired.insert(module.key)
            }
          }
          try await Task.sleep(for: .milliseconds(20))
          if await session.state == .ended { break }
        }
        let broadcastReport: [String: Any] = [
          "resources": resourceCount, "bodyByteCounts": bodyByteCounts,
          "bodyHashes": bodyHashes, "modules": moduleReceipts,
        ]
        let broadcastJSON = try JSONSerialization.data(
          withJSONObject: broadcastReport, options: [.sortedKeys])
        print("consumer broadcast=\(String(decoding: broadcastJSON, as: UTF8.self))")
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
