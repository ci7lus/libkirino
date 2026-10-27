// SPDX-License-Identifier: MPL-2.0

/// Whether an output is currently receiving presentation work.
public enum PlaybackOutputActivity: Sendable, Equatable {
  case active, suspended, inactive
}
public struct OutputActivitySnapshot: Sendable, Equatable {
  public let activity: PlaybackOutputActivity
  public let routeRevision: UInt64
}
