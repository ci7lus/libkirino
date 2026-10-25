// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

struct BroadcastCacheScope: Sendable, Equatable {
  let observation: AcquisitionIdentity
  let requestRevision: UInt64
  init(observation: AcquisitionIdentity, requestRevision: UInt64) {
    self.observation = observation
    self.requestRevision = requestRevision
  }
  init(_ key: BroadcastModuleKey) {
    observation = key.observation
    requestRevision = key.requestRevision
  }
}
struct BroadcastMetadataCache {
  private struct Entry {
    let storage: BroadcastMetadataStorage
    let native: NativeBroadcastMetadata
    var access: UInt64
  }
  private var scope: BroadcastCacheScope?
  private let work: BroadcastWorkCounter
  init(work: BroadcastWorkCounter = BroadcastWorkCounter()) { self.work = work }
  private func measured(_ key: BroadcastModuleKey) -> BroadcastMeasuredKey<BroadcastModuleKey> {
    .init(value: key, work: work)
  }
  private var entries: [BroadcastMeasuredKey<BroadcastModuleKey>: Entry] = [:]
  private var access: UInt64 = 0
  var count: Int { entries.count }
  mutating func activate(_ scope: BroadcastCacheScope) {
    guard self.scope != scope else { return }
    entries.removeAll(keepingCapacity: true)
    self.scope = scope
  }
  mutating func remove(_ keys: [BroadcastModuleKey]) {
    for key in keys { entries.removeValue(forKey: measured(key)) }
  }
  mutating func prune(_ active: Set<BroadcastModuleKey>) {
    entries = entries.filter { active.contains($0.key.value) }
  }
  func cached(_ key: BroadcastModuleKey) -> BroadcastMetadataStorage? {
    entries[measured(key)]?.storage
  }
  mutating func metadata(_ owner: NativeBroadcastBundle) throws -> BroadcastMetadataStorage {
    guard let view = kirino_module_bundle_view(owner.handle) else {
      throw BroadcastAccessError.stale
    }
    let key = BroadcastModuleKey(view.pointee.key)
    guard scope == BroadcastCacheScope(key) else { throw BroadcastAccessError.stale }
    access &+= 1
    if var cached = entries[measured(key)] {
      cached.access = access
      entries[measured(key)] = cached
      owner.work.hit()
      return cached.storage
    }
    return try metadata(NativeBroadcastMetadata(bundle: owner), work: owner.work)
  }
  mutating func metadata(_ native: NativeBroadcastMetadata, work: BroadcastWorkCounter) throws
    -> BroadcastMetadataStorage
  {
    guard let view = kirino_module_metadata_view(native.handle) else {
      throw BroadcastAccessError.stale
    }
    let key = BroadcastModuleKey(view.pointee.key)
    guard scope == BroadcastCacheScope(key) else { throw BroadcastAccessError.stale }
    access &+= 1
    if var cached = entries[measured(key)] {
      cached.access = access
      entries[measured(key)] = cached
      work.hit()
      return cached.storage
    }
    let value = try BroadcastMetadataStorage(metadata: native, work: work)
    if entries.count == 32,
      let oldest = entries.min(by: { $0.value.access < $1.value.access })?.key
    {
      entries.removeValue(forKey: oldest)
    }
    entries[measured(key)] = Entry(storage: value, native: native, access: access)
    return value
  }
}

private final class BroadcastAdmission: @unchecked Sendable {
  private let lock = NSLock()
  private var count = 0
  func enter() -> Bool {
    lock.withLock {
      guard count < 8 else { return false }
      count += 1
      return true
    }
  }
  func leave() { lock.withLock { count -= 1 } }
}
private final class NativeBroadcastWait: @unchecked Sendable {
  let handle: OpaquePointer
  init(_ handle: OpaquePointer) { self.handle = handle }
  deinit { kirino_broadcast_wait_release(handle) }
  func cancel() { kirino_broadcast_wait_cancel(handle) }
}
actor BroadcastExecutor {
  func presentationClock(
    proof: NativeClockProof, si: NativeSIInformation, clock: NativeCorrelation,
    service: PlaybackServiceID, identity: PresentationIdentity, time: KirinoTime
  ) -> KirinoBroadcastPresentedClock? {
    var view = KirinoBroadcastPresentedClock()
    let status = kirino_owned_clock_proof_broadcast(
      proof.handle, si.handle, clock.handle,
      KirinoServiceID(
        source: KirinoSourceID(value: service.sourceID.value), value: service.value),
      identity.trackID.native,
      identity.nativeEpoch, identity.scope.epoch, time, &view)
    return status == KIRINO_OK ? view : nil
  }
  nonisolated let work: BroadcastWorkCounter
  init() {
    let work = BroadcastWorkCounter()
    self.work = work
    cache = BroadcastMetadataCache(work: work)
  }
  private nonisolated let admission = BroadcastAdmission()
  private var cache: BroadcastMetadataCache
  private var scope: BroadcastCacheScope?
  private var catalog: BroadcastCatalog?
  private var full: BroadcastSnapshot?
  private var publicationOrder: UInt64 = 0
  nonisolated func statistics(_ control: BroadcastControl) async throws -> BroadcastWorkStatistics {
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    return try await readStatistics(control)
  }
  nonisolated func snapshot(_ control: BroadcastControl) async throws -> BroadcastSnapshot {
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    return try await read(control, cursor: nil, queuedAt: DispatchTime.now().uptimeNanoseconds)
      .snapshot
  }
  nonisolated func changes(_ control: BroadcastControl, after cursor: BroadcastCursor)
    async throws -> BroadcastDelta
  {
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    return try await read(
      control, cursor: cursor, queuedAt: DispatchTime.now().uptimeNanoseconds)
  }
  private func activate(_ stamp: BroadcastStamp) {
    let next = BroadcastCacheScope(
      observation: stamp.observation, requestRevision: stamp.requestRevision)
    guard scope != next else { return }
    full = nil
    catalog = nil
    cache = BroadcastMetadataCache(work: work)
    scope = next
    cache.activate(next)
    publicationOrder &+= 1
  }
  private func summary(_ collector: NativeBroadcastCollector) throws -> KirinoBroadcastSummary {
    var summary = KirinoBroadcastSummary()
    try broadcastStatus(kirino_broadcast_query(collector.handle, &summary))
    return summary
  }
  private func verify(_ collector: NativeBroadcastCollector, stamp: BroadcastStamp) throws {
    guard BroadcastStamp(try summary(collector).stamp) == stamp else {
      throw BroadcastAccessError.stale
    }
  }
  private func read(_ control: BroadcastControl, cursor: BroadcastCursor?, queuedAt: UInt64)
    throws
    -> BroadcastDelta
  {
    work.queued(DispatchTime.now().uptimeNanoseconds - queuedAt)
    let (collector, token) = try control.current()
    let query = try summary(collector)
    let stamp = BroadcastStamp(query.stamp)
    activate(stamp)
    if cursor == nil, let full, full.stamp == stamp {
      try control.validate(token)
      work.hit()
      return BroadcastDelta(
        snapshot: full, deletedModules: BroadcastCollection([]),
        deletedDIIs: BroadcastCollection([]))
    }
    full = nil
    publicationOrder &+= 1
    let order = publicationOrder
    var raw: OpaquePointer?
    let status: KirinoStatus
    if var cursor = cursor?.native {
      status = kirino_broadcast_changes(collector.handle, &cursor, &raw)
    } else {
      status = kirino_broadcast_changes(collector.handle, nil, &raw)
    }
    try broadcastStatus(status)
    guard let raw, let pointer = kirino_broadcast_delta_view(raw) else {
      throw BroadcastAccessError.stale
    }
    defer { kirino_broadcast_delta_release(raw) }
    let view = pointer.pointee
    let receipts = UnsafeBufferPointer(start: view.modules, count: view.module_count)
    var latest: [BroadcastModuleKey: (Int, KirinoBroadcastModuleChange)] = [:]
    for (index, change) in receipts.enumerated() {
      latest[BroadcastModuleKey(change.key)] = (index, change)
    }
    let native = latest.values.sorted { $0.0 < $1.0 }.map { $0.1 }
    var lease: OpaquePointer?
    let bytes =
      512 + native.count
      * (MemoryLayout<BroadcastModuleMetadataSnapshot>.stride
        + MemoryLayout<BroadcastModuleKey>.stride + 64)
    try broadcastStatus(kirino_broadcast_delta_reserve_copied_bytes(raw, bytes, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    let storage = InformationStorage(adopting: lease)
    let (diis, deletedDIIs) = try NativeBroadcastDIIs.collections(raw)
    let removed = native.filter { $0.deleted || $0.state != KIRINO_BROADCAST_ACCESS_AVAILABLE }
      .map { BroadcastModuleKey($0.key) }
    cache.remove(removed)
    if cursor == nil {
      cache.prune(Set(native.filter { !$0.deleted }.map { BroadcastModuleKey($0.key) }))
    }
    if view.resync_required {
      cache = BroadcastMetadataCache(work: work)
      cache.activate(scope!)
      catalog = nil
    }
    if view.catalog_changed { catalog = nil }
    if let nativeCatalog = kirino_broadcast_delta_catalog(raw) {
      let owner = try NativeBroadcastCatalog(retaining: nativeCatalog)
      catalog = BroadcastCatalog(owner)
    }
    var modules: [BroadcastModuleMetadataSnapshot] = []
    var deleted: [BroadcastModuleKey] = []
    for change in native {
      let key = BroadcastModuleKey(change.key)
      if change.deleted {
        deleted.append(key)
        continue
      }
      var resources: [BroadcastResourceMetadata] = []
      if change.state == KIRINO_BROADCAST_ACCESS_AVAILABLE {
        if let cached = cache.cached(key) {
          resources = cached.values
          work.hit()
        } else {
          var key = change.key
          var result = KirinoModuleMetadataResult()
          try broadcastStatus(
            kirino_broadcast_module_metadata(collector.handle, &key, &result))
          try broadcastAccess(result.state)
          guard let metadata = result.metadata else { throw BroadcastAccessError.stale }
          resources = try cache.metadata(
            NativeBroadcastMetadata(adopting: metadata), work: work
          ).values
        }
      }
      modules.append(
        BroadcastModuleMetadataSnapshot(
          key: key, state: BroadcastModuleState(change.state), reasons: change.reasons,
          metadataRevision: change.metadata_revision,
          resourceCount: change.resource_count, resources: BroadcastCollection(resources))
      )
    }
    let result = BroadcastSnapshot(
      stamp: BroadcastStamp(view.summary.stamp),
      requested: BroadcastInformation(rawValue: view.summary.requested_mask),
      observed: BroadcastInformation(rawValue: view.summary.observed_mask),
      catalogState: InformationState(view.summary.catalog),
      resourceState: InformationState(view.summary.resources),
      eventState: InformationState(view.summary.events),
      rawState: InformationState(view.summary.raw), catalog: catalog,
      modules: BroadcastCollection(modules, storage: storage),
      diis: diis,
      cursor: BroadcastCursor(native: view.next_cursor), gap: BroadcastGap(view.gap),
      requiresResynchronization: view.resync_required, storage: storage)
    try control.validate(token)
    try verify(collector, stamp: result.stamp)
    guard order == publicationOrder else { throw BroadcastAccessError.stale }
    if cursor == nil { full = result }
    return BroadcastDelta(
      snapshot: result, deletedModules: BroadcastCollection(deleted, storage: storage),
      deletedDIIs: deletedDIIs)
  }
  nonisolated func module(_ control: BroadcastControl, key: BroadcastModuleKey, timeout: Duration)
    async throws -> BroadcastModuleSnapshot
  {
    let started = ContinuousClock.now
    guard timeout > .zero, timeout <= .seconds(30) else {
      throw BroadcastAccessError.invalidRequest
    }
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    do {
      return try await waitForModule(control, key: key, deadline: started + timeout)
    } catch is CancellationError { throw BroadcastAccessError.cancelled }
  }
  private func waitForModule(
    _ control: BroadcastControl, key: BroadcastModuleKey, deadline: ContinuousClock.Instant
  ) async throws -> BroadcastModuleSnapshot {
    let (collector, token) = try control.current()
    let remaining = ContinuousClock.now.duration(to: deadline).components
    let milliseconds = remaining.seconds * 1000 + remaining.attoseconds / 1_000_000_000_000_000
    guard milliseconds > 0 else { throw BroadcastAccessError.deadline }
    var nativeKey = key.native
    var raw: OpaquePointer?
    try broadcastStatus(
      kirino_broadcast_wait_begin(
        collector.handle, &nativeKey, UInt32(min(milliseconds, 30000)), &raw))
    guard let raw else { throw BroadcastAccessError.limited }
    let wait = NativeBroadcastWait(raw)
    return try await withTaskCancellationHandler {
      while true {
        try Task.checkCancellation()
        try control.validate(token)
        var result = KirinoModuleResult()
        try broadcastStatus(kirino_broadcast_wait_poll(wait.handle, &result))
        if result.state == KIRINO_BROADCAST_ACCESS_PENDING
          || result.state == KIRINO_BROADCAST_ACCESS_LIMITED
        {
          try await Task.sleep(for: .milliseconds(10))
          continue
        }
        try broadcastAccess(result.state)
        guard let bundle = result.bundle else { throw BroadcastAccessError.stale }
        let owner = NativeBroadcastBundle(adopting: bundle, work: work)
        activate(BroadcastStamp(try summary(collector).stamp))
        let value = try cache.metadata(owner).snapshot(owner: owner)
        try Task.checkCancellation()
        try control.validate(token)
        var current = KirinoModuleMetadataResult()
        try broadcastStatus(
          kirino_broadcast_module_metadata(collector.handle, &nativeKey, &current))
        defer {
          if let metadata = current.metadata { kirino_module_metadata_release(metadata) }
        }
        try broadcastAccess(current.state)
        return value
      }
    } onCancel: {
      wait.cancel()
    }
  }
}
extension BroadcastExecutor {
  nonisolated func analysisSnapshot(_ result: AnalysisResult) async throws -> BroadcastSnapshot {
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    return try await convertAnalysisSnapshot(result)
  }
  private func convertAnalysisSnapshot(_ result: AnalysisResult) throws -> BroadcastSnapshot {
    guard let handle = result.handle, let pointer = kirino_analysis_result_view(handle) else {
      throw BroadcastAccessError.disabled
    }
    let view = pointer.pointee
    let state = view.state.broadcast
    guard state.requested_mask != 0 else { throw BroadcastAccessError.disabled }
    let stamp = BroadcastStamp(state.stamp)
    activate(stamp)
    if let full, full.stamp == stamp { return full }
    full = nil
    if let snapshot = view.broadcast {
      catalog = BroadcastCatalog(try NativeBroadcastCatalog(retaining: snapshot))
    }
    var lease: OpaquePointer?
    try broadcastStatus(
      kirino_analysis_result_reserve_broadcast_copied_bytes(
        handle,
        512 + view.module_count
          * (MemoryLayout<BroadcastModuleMetadataSnapshot>.stride + 64), &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    let storage = InformationStorage(adopting: lease)
    let (diis, _) = try NativeBroadcastDIIs.collections(view.broadcast_changes)
    var modules: [BroadcastModuleMetadataSnapshot] = []
    for module in UnsafeBufferPointer(start: view.modules, count: view.module_count)
    where module.has_key {
      let key = BroadcastModuleKey(module.key)
      var resources: [BroadcastResourceMetadata] = []
      var revision: UInt64 = 0
      if let bundle = module.bundle {
        kirino_module_bundle_retain(bundle)
        let owner = NativeBroadcastBundle(adopting: bundle, work: work)
        resources = try cache.metadata(owner).values
        revision = kirino_module_bundle_view(bundle)!.pointee.metadata_revision
      }
      modules.append(
        BroadcastModuleMetadataSnapshot(
          key: key, state: BroadcastModuleState(module.state), reasons: 0,
          metadataRevision: revision, resourceCount: resources.count,
          resources: BroadcastCollection(resources)))
    }
    let changes = view.broadcast_changes.flatMap {
      kirino_broadcast_delta_view($0)?.pointee
    }
    let cursor =
      changes?.next_cursor
      ?? KirinoBroadcastCursor(
        observation: state.stamp.observation, request_revision: state.stamp.request_revision,
        journal: KIRINO_BROADCAST_CHANGE_JOURNAL, next_sequence: 1, filter_identity: 0,
        loss_revision: 0, resynchronizing: false)
    func stateFor(_ flag: AnalysisInformation, _ item: KirinoAcquisitionItem)
      -> InformationState
    {
      if result.omitted.contains(flag) { return .limited }
      if result.unsupported.contains(flag) { return .unsupported }
      return InformationState(item)
    }
    let snapshot = BroadcastSnapshot(
      stamp: stamp, requested: BroadcastInformation(rawValue: state.requested_mask),
      observed: BroadcastInformation(rawValue: state.observed_mask),
      catalogState: stateFor(.applications, state.catalog),
      resourceState: stateFor(.resources, state.resources),
      eventState: stateFor(.dataEvents, state.events), rawState: stateFor(.rawSI, state.raw),
      catalog: catalog, modules: BroadcastCollection(modules, storage: storage), diis: diis,
      cursor: BroadcastCursor(native: cursor),
      gap: BroadcastGap(changes?.gap ?? KirinoBroadcastGap()),
      requiresResynchronization: changes?.resync_required ?? false, storage: storage)
    full = snapshot
    return snapshot
  }
  nonisolated func analysisModule(_ result: AnalysisResult, key: BroadcastModuleKey) async throws
    -> BroadcastModuleSnapshot
  {
    guard admission.enter() else { throw BroadcastAccessError.limited }
    defer { admission.leave() }
    return try await convertAnalysisModule(result, key: key)
  }
  private func convertAnalysisModule(_ result: AnalysisResult, key: BroadcastModuleKey) throws
    -> BroadcastModuleSnapshot
  {
    guard let view = result.handle.flatMap({ kirino_analysis_result_view($0)?.pointee }) else {
      throw BroadcastAccessError.disabled
    }
    activate(BroadcastStamp(view.state.broadcast.stamp))
    for module in UnsafeBufferPointer(start: view.modules, count: view.module_count)
    where module.has_key && BroadcastModuleKey(module.key) == key {
      try broadcastAccess(module.state)
      guard let bundle = module.bundle else { throw BroadcastAccessError.pending }
      kirino_module_bundle_retain(bundle)
      let owner = NativeBroadcastBundle(adopting: bundle, work: work)
      return try cache.metadata(owner).snapshot(owner: owner)
    }
    throw BroadcastAccessError.stale
  }
}
