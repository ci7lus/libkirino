// SPDX-License-Identifier: MPL-2.0
import AppKit
import Foundation

@main struct LaunchPlayback {
  @MainActor static func main() async throws {
    guard CommandLine.arguments.count == 3,
      let data = CommandLine.arguments[2].data(using: .utf8),
      let environment = try JSONSerialization.jsonObject(with: data) as? [String: String]
    else { throw CocoaError(.coderInvalidValue) }
    let bundle = URL(fileURLWithPath: CommandLine.arguments[1]).resolvingSymlinksInPath()
    let configuration = NSWorkspace.OpenConfiguration()
    configuration.createsNewApplicationInstance = true
    configuration.promptsUserIfNeeded = false
    configuration.environment = environment
    let app = try await NSWorkspace.shared.openApplication(at: bundle, configuration: configuration)
    guard app.bundleIdentifier == "io.github.ci7lus.libkirino.test",
      app.bundleURL?.resolvingSymlinksInPath() == bundle
    else { throw CocoaError(.executableNotLoadable) }
    print("{\"pid\":\(app.processIdentifier)}")
    fflush(stdout)
    let deadline =
      ContinuousClock.now
      + .seconds(180 + (environment["KIRINO_PERFORMANCE_SECONDS"].flatMap(Int.init) ?? 0))
    while !app.isTerminated, ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(100))
    }
    if !app.isTerminated {
      app.terminate()
      try await Task.sleep(for: .seconds(2))
      if !app.isTerminated { app.forceTerminate() }
      throw CocoaError(.executableRuntimeMismatch)
    }
  }
}
