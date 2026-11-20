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
  resourcesChanged: ([MMTApplicationDirectoryResourceChange]) async -> Void,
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
    case .resourcesChanged(let changes):
      await resourcesChanged(changes)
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

// A client adapter for cacheEvent. Resolve './' against the document URL first:
// an entry at startup/html/index.html stores prefix startup/html/, not scope root.
@MainActor
final class ApplicationDirectoryStoreExample {
  private var stored: [URL: MMTApplicationDirectoryCache] = [:]

  func store(
    _ reference: String, documentURL: URL, scopeRootURL: URL,
    scope: MMTApplicationResourceScope, application: MMTApplicationReceipt,
    observation: MMTApplicationPresentationObservation
  ) async throws {
    guard let url = URL(string: reference, relativeTo: documentURL)?.absoluteURL,
      url.scheme == scopeRootURL.scheme, url.host == scopeRootURL.host,
      url.port == scopeRootURL.port, url.query == nil, url.fragment == nil,
      let requested = URLComponents(url: url, resolvingAgainstBaseURL: true),
      let root = URLComponents(url: scopeRootURL, resolvingAgainstBaseURL: true),
      root.path.hasSuffix("/"), requested.path.hasPrefix(root.path)
    else {
      throw MMTApplicationDataError.invalidPath
    }
    let prefix = String(requested.path.dropFirst(root.path.count))
    let cache = try await observation.storeDirectory(prefix: prefix, in: scope)
    guard await observation.isCurrent(application), await observation.isCurrent(cache.receipt)
    else {
      cache.release()
      throw MMTApplicationDataError.stale
    }
    stored.updateValue(cache, forKey: url)?.release()
    // Only now may the client report store_finished. Keep the cache until release.
  }
  func resource(directoryURL: URL, path: String) throws -> MMTApplicationResource {
    guard let cache = stored[directoryURL] else { throw MMTApplicationDataError.absent }
    // Path includes the prefix and is relative to the broadcast scope root.
    return try cache.resource(path: path)
  }
  func release(_ url: URL) { stored.removeValue(forKey: url)?.release() }
  func changed(
    _ changes: [MMTApplicationDirectoryResourceChange],
    updated: (URL) -> Void
  ) {
    for change in changes {
      switch change {
      case .updated(let scope, _):
        for (url, cache) in stored where cache.contents.scope == scope { updated(url) }
      // Requery contents/receipt before replacing an immutable bundle.
      case .withdrawn(let scope):
        for url in stored.keys.filter({ stored[$0]?.contents.scope == scope }) { release(url) }
      }
    }
  }
  func clear() {
    for cache in stored.values { cache.release() }
    stored.removeAll()
    // Also call on sequence termination and on gap before adopting a new baseline.
  }
}
