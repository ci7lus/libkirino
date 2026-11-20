import Foundation
// SPDX-License-Identifier: MPL-2.0
import KirinoPlayer

// Compile without @testable against the source and generated packages.
// These callbacks belong to the client; libkirino does not execute HTML.
@MainActor
func observeApplications(
  _ session: PlaybackSession, fetchURL: (String) async throws -> String,
  applyDocument: (String, _ mayPresentUI: Bool) async -> Void,
  applyBackgroundColor: (UInt32?) async -> Void,
  deliverEvent: (MMTApplicationEvent) async -> Void,
  clearDocument: () async -> Void
) async throws {
  // Local/HTTP recordings use the same API. DVR throws .unsupported.
  let observation = try await session.observeMMTApplicationPresentation()
  // Use tags required by the application. The route also exposes declared tags.
  try await observation.setEventSelection(.init(generalTags: [40], nptReferenceTag: 41))
  for try await delivery in observation {
    let states: [MMTApplicationPresentationState]
    switch delivery {
    case .baseline(let state): states = [state]
    case .changes(let changes): states = changes.map { $0.state }
    case .event(let event):
      if await observation.isCurrent(event.application) { await deliverEvent(event) }
      continue
    case .gap:
      await clearDocument()  // A fresh baseline follows automatically.
      continue
    case .viewerParticipation, .unsupported: continue
    }
    for state in states {
      guard state.status == .available, let ait = state.ait else {
        // After seek, absent retransmissions leave acquisition pending.
        await clearDocument()
        continue
      }
      guard await observation.isCurrent(ait.receipt) else { continue }
      await applyBackgroundColor(state.layout?.backgroundColorRGB)  // nil differs from black (0).
      for application in ait.applications {
        // AUTOSTART; apply other control policies in the client.
        guard application.controlCode == 1,
          case .declared(let fields) = application.descriptor, fields.visibility != .reserved
        else { continue }
        let mayPresentUI = fields.visibility == .usersAndApplications
        // Invisible AUTOSTART applications still execute with UI permission false.
        switch application.entry {
        case .broadcast(let baseDirectory, let initialPath):
          guard
            let directory = state.directories.first(where: { $0.baseDirectory == baseDirectory })
          else { continue }
          let path = String(initialPath.prefix { $0 != "?" && $0 != "#" })
          do {
            let resource = try await observation.resource(
              path: path, in: directory.scope, timeout: .seconds(2))
            if await observation.isCurrent(ait.receipt),
              await observation.isCurrent(resource.receipt),
              let document = String(data: resource.body, encoding: .utf8)
            {
              await applyDocument(document, mayPresentUI)
            }
          } catch MMTApplicationDataError.stale {
            // Keep this observation. Its next baseline supplies the
            // resource scope validated at the new presentation point.
            continue
          }
        case .http(let url):
          let document = try await fetchURL(url)
          if await observation.isCurrent(ait.receipt) {
            await applyDocument(document, mayPresentUI)
          }
        case nil: break  // Includes unsupported recording-only entry declarations.
        }
      }
    }
  }
  await observation.cancel()
}
