// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum MMTApplicationDirectoryStatus: Sendable, Equatable {
  case pending, absent, complete, limited
  init(_ value: KirinoMMTApplicationResourceStatus) throws {
    switch value {
    case KIRINO_MMT_APPLICATION_RESOURCE_PENDING: self = .pending
    case KIRINO_MMT_APPLICATION_RESOURCE_ABSENT: self = .absent
    case KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE: self = .complete
    case KIRINO_MMT_APPLICATION_RESOURCE_LIMITED: self = .limited
    case KIRINO_MMT_APPLICATION_RESOURCE_STALE: throw MMTApplicationDataError.stale
    default: throw MMTApplicationDataError.nativeStatus(Int32(value.rawValue))
    }
  }
}

public struct MMTApplicationDirectoryFile: Sendable, Equatable {
  public enum Status: Sendable, Equatable { case pending, received, limited }
  /// Relative to the scope's base directory, including the requested prefix.
  public let path: String
  public let status: Status
}

/// Coalesced resource progress for a currently presented directory scope.
/// Requery contents on `updated`; it does not mean every file is received.
public enum MMTApplicationDirectoryResourceChange: Sendable, Equatable {
  case updated(scope: MMTApplicationResourceScope, revision: UInt64)
  case withdrawn(scope: MMTApplicationResourceScope)
  var scope: MMTApplicationResourceScope {
    switch self {
    case .updated(let scope, _), .withdrawn(let scope): scope
    }
  }
}

/// An immutable manifest. Only complete membership plus every body is `.complete`.
/// Metadata and receipt ownership does not keep broadcast file bodies alive.
public struct MMTApplicationDirectoryContents: Sendable {
  public let status: MMTApplicationDirectoryStatus
  public var scope: MMTApplicationResourceScope { storage.scope }
  public var prefix: String { storage.prefix }
  public var revision: UInt64 { storage.revision }
  public var membershipComplete: Bool { storage.membershipComplete }
  public var files: [MMTApplicationDirectoryFile] { storage.files }
  public var receivedCount: Int { storage.receivedCount }
  fileprivate let storage: MMTApplicationDirectoryMetadata

  init(adopting result: KirinoMMTApplicationDirectoryResult, presentationEpoch: UInt64) throws {
    guard let handle = result.directory else {
      if result.status == KIRINO_MMT_APPLICATION_RESOURCE_STALE {
        throw MMTApplicationDataError.stale
      }
      throw MMTApplicationDataError.limited
    }
    let owner = MMTApplicationDirectorySnapshotOwner(handle)
    status = try .init(result.status)
    storage = try .init(owner: owner, presentationEpoch: presentationEpoch)
  }
}

/// Checks scope, complete membership and file incarnations at a presented point.
/// It remains usable after cache release and holds metadata, never file bodies.
public struct MMTApplicationDirectoryCacheReceipt: Sendable {
  public var scope: MMTApplicationResourceScope { storage.scope }
  var presentationEpoch: UInt64 { scope.presentationEpoch }
  var native: OpaquePointer { storage.owner.handle }
  fileprivate let storage: MMTApplicationDirectoryMetadata
}

/// A complete immutable directory subtree, retained within the resource quota.
public final class MMTApplicationDirectoryCache: @unchecked Sendable {
  public let contents: MMTApplicationDirectoryContents
  public var receipt: MMTApplicationDirectoryCacheReceipt { .init(storage: contents.storage) }
  public var isReleased: Bool { storage.lock.withLock { storage.handle == nil } }
  private let storage: MMTApplicationDirectoryCacheStorage

  init(adopting handle: OpaquePointer, presentationEpoch: UInt64) throws {
    let storage = MMTApplicationDirectoryCacheStorage(handle)
    self.storage = storage
    guard let snapshot = kirino_mmt_application_directory_cache_snapshot(handle) else {
      throw MMTApplicationDataError.stale
    }
    kirino_mmt_application_directory_snapshot_retain(snapshot)
    contents = try .init(
      adopting: .init(status: KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE, directory: snapshot),
      presentationEpoch: presentationEpoch)
  }
  /// Drops this bundle's file ownership synchronously; repeated release is harmless.
  /// Individually obtained resources remain readable. Receipt identity is unchanged.
  public func release() { storage.release() }

  /// The path is relative to the scope's base directory, including this prefix.
  /// After release, new reads fail with `.cancelled`.
  public func resource(path: String) throws -> MMTApplicationResource {
    let bytes = Array(path.utf8)
    let result = try storage.lock.withLock {
      guard let handle = storage.handle else { throw MMTApplicationDataError.cancelled }
      var result = KirinoMMTApplicationResourceResult()
      let status = bytes.withUnsafeBufferPointer {
        kirino_mmt_application_directory_cache_resource(handle, $0.baseAddress, $0.count, &result)
      }
      try checkDirectoryCall(status)
      return result
    }
    guard let resource = result.resource else { throw MMTApplicationDataError.absent }
    return try .init(adopting: resource, presentationEpoch: contents.scope.presentationEpoch)
  }
}

private final class MMTApplicationDirectorySnapshotOwner: @unchecked Sendable {
  let handle: OpaquePointer
  init(_ handle: OpaquePointer) { self.handle = handle }
  deinit { kirino_mmt_application_directory_snapshot_release(handle) }
}
private final class MMTApplicationDirectoryMetadata: Sendable {
  let owner: MMTApplicationDirectorySnapshotOwner
  let lease: InformationStorage
  let scope: MMTApplicationResourceScope
  let prefix: String
  let revision: UInt64
  let membershipComplete: Bool
  let files: [MMTApplicationDirectoryFile]
  let receivedCount: Int
  init(owner: MMTApplicationDirectorySnapshotOwner, presentationEpoch: UInt64) throws {
    self.owner = owner
    guard let v = kirino_mmt_application_directory_snapshot_view(owner.handle)?.pointee else {
      throw MMTApplicationDataError.stale
    }
    let values = nativeValues(v.files, v.file_count)
    let bytes = 512 + v.prefix.size + values.reduce(0) { $0 + 128 + $1.path.size }
    var reservation: OpaquePointer?
    let status = kirino_mmt_application_directory_snapshot_reserve_copied_bytes(
      owner.handle, bytes, &reservation)
    guard status == KIRINO_OK, let reservation else { throw MMTApplicationDataError(status) }
    lease = InformationStorage(adopting: reservation)
    scope = .init(native: v.scope, presentationEpoch: presentationEpoch)
    prefix = mmtApplicationString(v.prefix)
    revision = v.revision
    membershipComplete = v.membership_complete
    receivedCount = v.received_count
    files = values.map {
      .init(
        path: mmtApplicationString($0.path),
        status: $0.status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE
          ? .received : $0.status == KIRINO_MMT_APPLICATION_RESOURCE_LIMITED ? .limited : .pending)
    }
  }
}
private final class MMTApplicationDirectoryCacheStorage: @unchecked Sendable {
  let lock = NSLock()
  var handle: OpaquePointer?
  init(_ handle: OpaquePointer) { self.handle = handle }
  func release() {
    let previous = lock.withLock {
      let previous = handle
      handle = nil
      return previous
    }
    if let previous { kirino_mmt_application_directory_cache_release(previous) }
  }
  deinit { release() }
}

func checkDirectoryCall(_ status: KirinoStatus) throws {
  guard status == KIRINO_OK else {
    throw status == KIRINO_INVALID_DATA ? .invalidPath : MMTApplicationDataError(status)
  }
}
func adoptDirectoryCache(_ result: KirinoMMTApplicationDirectoryCacheResult, epoch: UInt64) throws
  -> MMTApplicationDirectoryCache?
{
  switch result.status {
  case KIRINO_MMT_APPLICATION_RESOURCE_PENDING: return nil
  case KIRINO_MMT_APPLICATION_RESOURCE_ABSENT: throw MMTApplicationDataError.absent
  case KIRINO_MMT_APPLICATION_RESOURCE_STALE: throw MMTApplicationDataError.stale
  case KIRINO_MMT_APPLICATION_RESOURCE_LIMITED: throw MMTApplicationDataError.limited
  case KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE:
    guard let handle = result.cache else { throw MMTApplicationDataError.stale }
    return try .init(adopting: handle, presentationEpoch: epoch)
  default: throw MMTApplicationDataError.nativeStatus(Int32(result.status.rawValue))
  }
}

extension MMTApplicationPresentationObservation {
  /// Reads declared files and their reception status at the current presented point.
  /// Prefixes are relative to the scope's base directory: `""` or `"./"` is its
  /// root; other prefixes end in `/`. Unsafe paths fail with `.invalidPath`.
  public func directoryContents(prefix: String, in scope: MMTApplicationResourceScope) async throws
    -> MMTApplicationDirectoryContents
  {
    try requireDirectoryLifetime(scope)
    let contents = try await coordinator.directoryContents(prefix: prefix, scope: scope)
    try requireDirectoryLifetime(scope)
    return contents
  }
  /// Waits for the whole declared subtree, then atomically retains its bodies.
  /// Missing, stale and limited directories fail immediately. An incomplete
  /// directory at recording EOF fails with `.unavailableAtEnd`.
  public func storeDirectory(
    prefix: String, in scope: MMTApplicationResourceScope,
    timeout: Duration = .seconds(5)
  ) async throws -> MMTApplicationDirectoryCache {
    let deadline = ContinuousClock.now + timeout
    while true {
      try requireDirectoryLifetime(scope)
      guard ContinuousClock.now < deadline else { throw MMTApplicationDataError.timedOut }
      if let cache = try await coordinator.cacheDirectory(prefix: prefix, scope: scope) {
        let current = await coordinator.isCurrent(cache.receipt)
        try requireDirectoryLifetime(scope)
        guard current else { throw MMTApplicationDataError.stale }
        guard ContinuousClock.now < deadline else { throw MMTApplicationDataError.timedOut }
        return cache
      }
      try requireDirectoryLifetime(scope)
      if lifetime.atEnd { throw MMTApplicationDataError.unavailableAtEnd }
      try await Task.sleep(for: .milliseconds(10))
    }
  }
  /// Revalidates the complete subtree at the current presented point. Releasing
  /// a cache does not invalidate its metadata receipt; changing scope/epoch does.
  public func isCurrent(_ receipt: MMTApplicationDirectoryCacheReceipt) async -> Bool {
    guard lifetime.matches(receipt.presentationEpoch) else { return false }
    let current = await coordinator.isCurrent(receipt)
    return lifetime.matches(receipt.presentationEpoch) && current
  }
  private func requireDirectoryLifetime(_ scope: MMTApplicationResourceScope) throws {
    try Task.checkCancellation()
    guard lifetime.canRead else { throw lifetime.failure ?? .cancelled }
    guard lifetime.matches(scope.presentationEpoch) else { throw MMTApplicationDataError.stale }
  }
}
