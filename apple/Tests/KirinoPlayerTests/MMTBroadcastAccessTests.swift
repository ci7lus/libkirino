// SPDX-License-Identifier: MPL-2.0
import Foundation
import XCTest

@testable import KirinoPlayer

/// Data broadcasting is not collected from MMT inputs. Access reports the
/// typed `unsupported` failure rather than a raw native status.
final class MMTBroadcastAccessTests: XCTestCase, @unchecked Sendable {
  func testMMTBroadcastAccessIsUnsupported() async throws {
    let url = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
      .deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent(".local/fixtures/bs4k-config-boundary.mmts")
    try XCTSkipUnless(FileManager.default.fileExists(atPath: url.path), "MMT fixture missing")
    let backend = await FakeOutput()
    await OutputActor.run { backend.autoComplete = true }
    let session = await PlaybackSession(
      output: AppleOutput(backend: backend), workerFactory: { MediaWorker() })
    _ = try await session.prepare(PlaybackSourceContext(.file(url)))
    await session.setBroadcastRequest(.init(information: [.catalog, .resources, .events]))
    try await session.play()
    var failure: BroadcastAccessError?
    let deadline = Date().addingTimeInterval(20)
    while Date() < deadline {
      do { _ = try await session.broadcastSnapshot() } catch let error as BroadcastAccessError {
        if error != .pending {
          failure = error
          break
        }
      }
      try await Task.sleep(for: .milliseconds(100))
    }
    XCTAssertEqual(failure, .unsupported)
    await session.stop()
  }
}
