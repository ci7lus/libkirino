// SPDX-License-Identifier: MPL-2.0
import Foundation

/// Generated transport streams for the commercial skip tests. A checkout has none until
/// something builds them, and `swift test` does not run the CTest setup that also can.
enum CommercialFixtures {
  struct GenerationFailed: Error, CustomStringConvertible { let description: String }

  private static let options = [
    "commercial-grid": [String](),
    "commercial-grid-stereo": ["--stereo"],
    "commercial-grid-30mbps": ["--video-bitrate", "30000000"],
  ]
  private static let lock = NSLock()
  nonisolated(unsafe) private static var ready = Set<String>()
  private static let root = URL(fileURLWithPath: #filePath)
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    .deletingLastPathComponent()

  /// The stream's URL, generating it first if needed. The JSON beside it has the same base name.
  static func transportStream(_ name: String) throws -> URL {
    guard let arguments = options[name] else {
      throw GenerationFailed(description: "unknown fixture \(name)")
    }
    let url = root.appendingPathComponent(".local/build/\(name).ts")
    lock.lock()
    defer { lock.unlock() }
    guard !ready.contains(name) else { return url }
    let script = root.appendingPathComponent("tests/probes/make_commercial_fixture.py")
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    process.arguments = ["python3", script.path, url.path] + arguments
    let errors = Pipe()
    process.standardError = errors
    try process.run()
    let message = errors.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    guard process.terminationStatus == 0 else {
      throw GenerationFailed(description: "\(name): " + String(decoding: message, as: UTF8.self))
    }
    ready.insert(name)
    return url
  }
}
