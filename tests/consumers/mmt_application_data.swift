// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer

// Compile without @testable against both the source and generated packages.
@MainActor
func observeApplications(
  _ session: PlaybackSession, fetchURL: (String) async throws -> String
) async throws {
  let observation = try await session.observeMMTApplicationPresentation()
  try await observation.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
  for try await delivery in observation {
    let states: [MMTApplicationPresentationState]
    switch delivery {
    case .baseline(let state): states = [state]
    case .changes(let changes): states = changes.map { $0.state }
    case .gap: continue
    case .event, .viewerParticipation, .unsupported: continue
    }
    for state in states {
      guard let ait = state.ait, await observation.isCurrent(ait.receipt) else { continue }
      for application in ait.applications {
        switch application.entry {
        case .broadcast(let baseDirectory, let initialPath):
          guard
            let directory = state.directories.first(where: { $0.baseDirectory == baseDirectory })
          else {
            continue
          }
          let path = String(initialPath.prefix { $0 != "?" && $0 != "#" })
          let resource = try await observation.resource(
            path: path, in: directory.scope, timeout: .seconds(2))
          if await observation.isCurrent(ait.receipt), await observation.isCurrent(resource.receipt)
          {
            _ = resource.withUnsafeBytes { $0.count }
          }
        case .http(let url):
          let document = try await fetchURL(url)
          if await observation.isCurrent(ait.receipt) { _ = document }
        case nil: break
        }
      }
    }
    break
  }
  await observation.cancel()
}
