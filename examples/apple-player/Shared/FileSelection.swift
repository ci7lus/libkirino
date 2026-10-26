// SPDX-License-Identifier: MPL-2.0
import Foundation
import Observation

final class SecurityScopedPlaybackFile {
  let url: URL
  private let stopAccessing: (URL) -> Void
  private let hasAccess: Bool

  init(
    url: URL,
    startAccessing: (URL) -> Bool = { $0.startAccessingSecurityScopedResource() },
    stopAccessing: @escaping (URL) -> Void = { $0.stopAccessingSecurityScopedResource() }
  ) {
    self.url = url
    self.stopAccessing = stopAccessing
    hasAccess = startAccessing(url)
  }

  deinit {
    if hasAccess { stopAccessing(url) }
  }
}

@MainActor @Observable final class SampleFileSelection {
  var text = "" {
    didSet {
      if text != selectedFile?.url.path { selectedFile = nil }
    }
  }
  private(set) var selectedFile: SecurityScopedPlaybackFile?
  @ObservationIgnored private let acquire: (URL) -> SecurityScopedPlaybackFile

  init(
    acquire: @escaping (URL) -> SecurityScopedPlaybackFile = { SecurityScopedPlaybackFile(url: $0) }
  ) {
    self.acquire = acquire
  }

  func select(_ url: URL) {
    selectedFile = acquire(url)
    text = url.path
  }
}
