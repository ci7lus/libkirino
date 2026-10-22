// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct BroadcastWorkStatistics: Sendable, Codable {
  public let active: Bool
  public let native: [String: UInt64]
  public let retained: [String: UInt64]
  public let scope: [String: UInt64]
  public let swiftMetadataConversions, metadataCopyBytes, bodyCopyBytes: UInt64
  public let cacheKeyHashTargets, cacheKeyEqualityTargets: UInt64
  public let queueWait, coordinatorHandling: [String: UInt64]
  public let handoffCalls, handoffTotalNanoseconds, handoffMaxNanoseconds,
    handoffP99UpperBoundNanoseconds: UInt64
}
struct BroadcastLatency: Sendable, Equatable {
  private var bins = [UInt64](repeating: 0, count: 8)
  private var count: UInt64 = 0
  private var maximum: UInt64 = 0
  mutating func record(_ nanos: UInt64) {
    let thresholds: [UInt64] = [1000, 10000, 100000, 500000, 1_000_000, 2_000_000, 5_000_000]
    bins[thresholds.firstIndex(where: { nanos <= $0 }) ?? 7] += 1
    count += 1
    maximum = max(maximum, nanos)
  }
  var summary: [String: UInt64] {
    guard count > 0 else {
      return ["samples": 0, "maximumNanoseconds": 0, "p99UpperBoundNanoseconds": 0]
    }
    let thresholds: [UInt64] = [
      1000, 10000, 100000, 500000, 1_000_000, 2_000_000, 5_000_000, maximum,
    ]
    var seen: UInt64 = 0
    for index in bins.indices {
      seen += bins[index]
      if seen >= (count * 99 + 99) / 100 {
        return [
          "samples": count, "maximumNanoseconds": maximum,
          "p99UpperBoundNanoseconds": thresholds[index],
        ]
      }
    }
    return [
      "samples": count, "maximumNanoseconds": maximum, "p99UpperBoundNanoseconds": maximum,
    ]
  }
}
struct BroadcastMeasuredKey<Value: Hashable & Sendable>: Hashable, Sendable {
  let value: Value
  let work: BroadcastWorkCounter
  func hash(into hasher: inout Hasher) {
    work.hashedKey()
    value.hash(into: &hasher)
  }
  static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.work.comparedKey()
    return lhs.value == rhs.value
  }
}
extension BroadcastExecutor {
  func readStatistics(_ control: BroadcastControl) throws -> BroadcastWorkStatistics {
    guard let (collector, active) = control.diagnostics() else {
      throw BroadcastAccessError.disabled
    }
    var native = KirinoBroadcastWork()
    try broadcastStatus(kirino_broadcast_work(collector.handle, &native))
    var diagnostics = KirinoBroadcastDiagnostics()
    try broadcastStatus(kirino_broadcast_diagnostics(collector.handle, &diagnostics))
    let value = work.value
    let c = native.counters
    let r = native.retention
    let s = native.summary
    return BroadcastWorkStatistics(
      active: active,
      native: [
        "resourceDescriptorBuilds": c.resource_descriptor_builds, "parse": c.parse,
        "collectionBuild": c.collection_build, "indexBuild": c.index_build,
        "moduleMetadataCopies": c.module_metadata_copies,
        "moduleMetadataCopyBytes": c.module_metadata_copy_bytes,
        "resourceMetadataCopies": c.resource_metadata_copies,
        "resourceMetadataCopyBytes": c.resource_metadata_copy_bytes,
        "resourceComparisons": c.resource_comparisons, "moduleVisits": c.module_visits,
        "rosterVisits": c.roster_visits,
        "changeVisits": c.change_visits, "cacheEqualityTargets": c.cache_equal_items,
        "cacheEqualityBytes": c.cache_equal_bytes,
        "bodyCopyBytes": c.body_copy_bytes, "assemblyCopyBytes": c.assembly_copy_bytes,
        "ingressCopyBytes": c.ingress_copy_bytes,
        "fullReads": c.full_reads, "deltaReads": c.delta_reads,
      ],
      retained: [
        "totalChargedBytes": UInt64(r.retained_bytes),
        "nativeStorageBytes": UInt64(r.storage_bytes),
        "metadataSubsetBytes": UInt64(r.metadata_bytes),
        "copiedBytes": UInt64(r.copied_bytes),
        "controlBytes": UInt64(r.control_bytes),
        "metadataStorageBytes": UInt64(r.metadata_storage_bytes),
        "wireBytes": UInt64(r.wire_bytes), "expandedBytes": UInt64(r.expanded_bytes),
        "ingressBytes": UInt64(r.ingress_bytes), "rawBytes": UInt64(r.raw_bytes),
        "eventBytes": UInt64(r.event_bytes),
        "handles": UInt64(r.handles), "reservations": UInt64(r.reservations),
        "waiters": UInt64(r.waiters),
      ],
      scope: [
        "resourcesAvailable": s.resources.state == KIRINO_ACQUISITION_AVAILABLE ? 1 : 0,
        "resourceReasons": UInt64(s.resources.reasons),
        "requestedMask": UInt64(s.requested_mask),
        "ingressRetiredDrops": diagnostics.ingress_retired_drops,
        "ingressCapacityDrops": diagnostics.ingress_capacity_drops,
        "ingressBudgetDrops": diagnostics.ingress_budget_drops,
        "lastDropEpoch": diagnostics.last_drop_epoch,
        "lastDropOffset": diagnostics.last_drop_offset,
        "source": s.stamp.observation.source.value,
        "acquisitionEpoch": s.stamp.observation.acquisition_epoch,
        "requestRevision": s.stamp.request_revision,
        "contentRevision": s.stamp.content_revision,
        "stateRevision": s.stamp.state_revision, "progressRevision": s.progress_revision,
        "diagnosticRevision": s.diagnostic_revision,
        "moduleCount": UInt64(native.module_count),
        "resourceCount": UInt64(native.resource_count), "eventSequence": s.event_sequence,
        "ingressGaps": s.ingress_gaps, "eventLossReasons": UInt64(s.event_loss_reasons),
      ],
      swiftMetadataConversions: value.swiftMetadataConversions,
      metadataCopyBytes: value.metadataCopyBytes,
      bodyCopyBytes: value.bodyCopyBytes, cacheKeyHashTargets: value.cacheKeyHashTargets,
      cacheKeyEqualityTargets: value.cacheKeyEqualityTargets,
      queueWait: value.queueWait.summary,
      coordinatorHandling: value.coordinatorHandling.summary,
      handoffCalls: native.handoff_calls,
      handoffTotalNanoseconds: native.handoff_total_ns,
      handoffMaxNanoseconds: native.handoff_max_ns,
      handoffP99UpperBoundNanoseconds: native.handoff_p99_upper_ns)
  }
}
