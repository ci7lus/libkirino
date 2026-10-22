// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

func broadcastStatus(_ status: KirinoStatus) throws {
  switch status {
  case KIRINO_OK: return
  case KIRINO_LIMIT: throw BroadcastAccessError.limited
  case KIRINO_CANCELLED: throw BroadcastAccessError.cancelled
  case KIRINO_SOURCE_CHANGED: throw BroadcastAccessError.stale
  default: throw BroadcastAccessError.nativeStatus(Int32(status.rawValue))
  }
}
func broadcastAccess(_ state: KirinoBroadcastAccessState) throws {
  switch state {
  case KIRINO_BROADCAST_ACCESS_AVAILABLE: return
  case KIRINO_BROADCAST_ACCESS_PENDING: throw BroadcastAccessError.pending
  case KIRINO_BROADCAST_ACCESS_STALE: throw BroadcastAccessError.stale
  case KIRINO_BROADCAST_ACCESS_LIMITED: throw BroadcastAccessError.limited
  case KIRINO_BROADCAST_ACCESS_UNSUPPORTED: throw BroadcastAccessError.unsupported
  case KIRINO_BROADCAST_ACCESS_CANCELLED: throw BroadcastAccessError.cancelled
  case KIRINO_BROADCAST_ACCESS_DEADLINE: throw BroadcastAccessError.deadline
  case KIRINO_BROADCAST_ACCESS_DISABLED: throw BroadcastAccessError.disabled
  default: throw BroadcastAccessError.invalidRequest
  }
}
let broadcastCopyPrefix = 16
func broadcastData(pointer: UnsafePointer<UInt8>?, count: Int, storage: InformationStorage) -> Data
{
  guard count > 0, let pointer else { return Data() }
  let allocation = UnsafeMutableRawPointer.allocate(
    byteCount: count + broadcastCopyPrefix, alignment: 16)
  allocation.initializeMemory(as: UInt8.self, repeating: 0, count: broadcastCopyPrefix)
  allocation.advanced(by: broadcastCopyPrefix).copyMemory(from: pointer, byteCount: count)
  let buffer = Data(
    bytesNoCopy: allocation, count: count + broadcastCopyPrefix,
    deallocator: .custom { pointer, _ in
      withExtendedLifetime(storage) { pointer.deallocate() }
    })
  // A nonzero range keeps small payloads from discarding the quota-owning buffer.
  return buffer[broadcastCopyPrefix..<broadcastCopyPrefix + count]
}
struct BroadcastWork: Sendable, Equatable {
  var swiftMetadataConversions: UInt64 = 0
  var bodyCopyBytes: UInt64 = 0
  var metadataCopyBytes: UInt64 = 0
  var cacheHits: UInt64 = 0
  var cacheKeyHashTargets: UInt64 = 0
  var cacheKeyEqualityTargets: UInt64 = 0
  var queueWait = BroadcastLatency()
  var coordinatorHandling = BroadcastLatency()
}
final class BroadcastWorkCounter: @unchecked Sendable {
  private let lock = NSLock()
  private var work = BroadcastWork()
  var value: BroadcastWork { lock.withLock { work } }
  func copiedBody(_ count: Int) { lock.withLock { work.bodyCopyBytes &+= UInt64(count) } }
  func projected(records: Int, bytes: Int) {
    lock.withLock {
      work.swiftMetadataConversions &+= UInt64(records)
      work.metadataCopyBytes &+= UInt64(bytes)
    }
  }
  func hashedKey() { lock.withLock { work.cacheKeyHashTargets &+= 1 } }
  func comparedKey() { lock.withLock { work.cacheKeyEqualityTargets &+= 1 } }
  func queued(_ nanos: UInt64) { lock.withLock { work.queueWait.record(nanos) } }
  func coordinated(_ nanos: UInt64) { lock.withLock { work.coordinatorHandling.record(nanos) } }
  func hit() { lock.withLock { work.cacheHits &+= 1 } }
}
final class NativeBroadcastBundle: @unchecked Sendable {
  let handle: OpaquePointer
  let work: BroadcastWorkCounter
  init(adopting handle: OpaquePointer, work: BroadcastWorkCounter) {
    self.handle = handle
    self.work = work
  }
  deinit { kirino_module_bundle_release(handle) }
  func reserveCopy(_ count: Int) throws -> InformationStorage {
    var lease: OpaquePointer?
    try broadcastStatus(kirino_module_bundle_reserve_copied_bytes(handle, count, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    return InformationStorage(adopting: lease)
  }
}
final class NativeBroadcastMetadata: @unchecked Sendable {
  let handle: OpaquePointer
  init(adopting handle: OpaquePointer) { self.handle = handle }
  convenience init(bundle: NativeBroadcastBundle) throws {
    var value: OpaquePointer?
    try broadcastStatus(kirino_module_bundle_metadata(bundle.handle, &value))
    guard let value else { throw BroadcastAccessError.stale }
    self.init(adopting: value)
  }
  deinit { kirino_module_metadata_release(handle) }
  func reserveCopy(_ count: Int) throws -> InformationStorage {
    var lease: OpaquePointer?
    try broadcastStatus(kirino_module_metadata_reserve_copied_bytes(handle, count, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    return InformationStorage(adopting: lease)
  }
}
struct BroadcastResourceIndex: Sendable {
  private struct Selected: Sendable {
    let descriptor: BroadcastResourceMetadata
    let ordinal: Int
    var ambiguous: Bool
  }
  private let work: BroadcastWorkCounter
  init(work: BroadcastWorkCounter = BroadcastWorkCounter()) { self.work = work }
  private func measured(_ key: BroadcastResourceKey) -> BroadcastMeasuredKey<BroadcastResourceKey> {
    .init(value: key, work: work)
  }
  private var values: [BroadcastMeasuredKey<BroadcastResourceKey>: Selected] = [:]
  mutating func insert(_ ordinal: Int, for descriptor: BroadcastResourceMetadata) {
    if var selected = values[measured(descriptor.key)] {
      selected.ambiguous = true
      values[measured(descriptor.key)] = selected
    } else {
      values[measured(descriptor.key)] = Selected(
        descriptor: descriptor, ordinal: ordinal, ambiguous: false)
    }
  }
  func ordinal(for descriptor: BroadcastResourceMetadata) -> Int? {
    guard let selected = values[measured(descriptor.key)], !selected.ambiguous,
      selected.descriptor == descriptor
    else { return nil }
    return selected.ordinal
  }
}
final class BroadcastMetadataStorage: Sendable {
  let key: BroadcastModuleKey
  let values: [BroadcastResourceMetadata]
  let index: BroadcastResourceIndex
  convenience init(owner: NativeBroadcastBundle) throws {
    try self.init(metadata: NativeBroadcastMetadata(bundle: owner), work: owner.work)
  }
  init(metadata owner: NativeBroadcastMetadata, work: BroadcastWorkCounter) throws {
    guard let pointer = kirino_module_metadata_view(owner.handle) else {
      throw BroadcastAccessError.stale
    }
    let view = pointer.pointee
    key = BroadcastModuleKey(view.key)
    let native = UnsafeBufferPointer(start: view.resources, count: view.resource_count)
    var bytes = 0
    var fields = 0
    var parameters = 0
    for value in native {
      for field in [value.content_type, value.content_location, value.locator]
      where field.present {
        bytes += field.size
        fields += 1
      }
      for parameter in UnsafeBufferPointer(
        start: value.parameters, count: value.parameter_count)
      {
        bytes += parameter.name.size + parameter.value.size
        fields += 2
      }
      parameters += value.parameter_count
    }
    let estimate =
      512 + native.count * (MemoryLayout<BroadcastResourceMetadata>.stride + 96)
      + parameters * MemoryLayout<BroadcastMIMEParameter>.stride + bytes + fields
      * (broadcastCopyPrefix + 64)
    let lease = try owner.reserveCopy(estimate)
    func field(_ value: KirinoBroadcastStringView) -> BroadcastHeaderValue? {
      guard value.present else { return nil }
      let pointer = value.bytes.map {
        UnsafeRawPointer($0).assumingMemoryBound(to: UInt8.self)
      }
      return BroadcastHeaderValue(
        bytes: broadcastData(pointer: pointer, count: value.size, storage: lease),
        storage: lease)
    }
    var copied: [BroadcastResourceMetadata] = []
    copied.reserveCapacity(native.count)
    var lookup = BroadcastResourceIndex(work: work)
    for value in native {
      guard BroadcastModuleKey(value.module) == key else { throw BroadcastAccessError.stale }
      let parameters = UnsafeBufferPointer(
        start: value.parameters, count: value.parameter_count
      ).map {
        BroadcastMIMEParameter(name: field($0.name)!, value: field($0.value)!)
      }
      let descriptor = BroadcastResourceMetadata(
        key: BroadcastResourceKey(module: key, ordinal: value.ordinal),
        byteCount: value.byte_count,
        contentType: field(value.content_type),
        contentLocation: field(value.content_location),
        locator: field(value.locator), parameters: parameters, storage: lease)
      lookup.insert(value.ordinal, for: descriptor)
      copied.append(descriptor)
    }
    values = copied
    index = lookup
    work.projected(records: copied.count, bytes: bytes)
  }
  func snapshot(owner: NativeBroadcastBundle) throws -> BroadcastModuleSnapshot {
    guard let pointer = kirino_module_bundle_view(owner.handle),
      BroadcastModuleKey(pointer.pointee.key) == key,
      pointer.pointee.resource_count == values.count
    else { throw BroadcastAccessError.stale }
    let storage = try owner.reserveCopy(
      128 + values.count * MemoryLayout<BroadcastResource>.stride)
    return BroadcastModuleSnapshot(
      key: key,
      resources: try values.map {
        guard index.ordinal(for: $0) != nil else { throw BroadcastAccessError.stale }
        return BroadcastResource(metadata: $0, owner: owner, storage: storage)
      }, storage: storage)
  }
}
