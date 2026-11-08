// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum BroadcastAccessError: Error, Sendable, Equatable {
  case pending, stale, limited, unsupported, cancelled, deadline, disabled, invalidRequest
  case nativeStatus(Int32)
}
public struct BroadcastModuleKey: Sendable, Hashable {
  public let observation: AcquisitionIdentity
  public let service: PlaybackServiceID
  public let requestRevision, moduleRevision: UInt64
  public let downloadID, transactionID: UInt32
  public let pid, moduleID: UInt16
  public let componentTag, dataEventID, wireVersion: UInt8
  init(_ value: KirinoModuleKey) {
    observation = AcquisitionIdentity(value.observation)
    service = PlaybackServiceID(value.service)
    requestRevision = value.request_revision
    moduleRevision = value.module_revision
    downloadID = value.download_id
    transactionID = value.transaction_id
    pid = value.pid
    moduleID = value.module_id
    componentTag = value.component_tag
    dataEventID = value.data_event_id
    wireVersion = value.wire_version
  }
  var native: KirinoModuleKey {
    KirinoModuleKey(
      observation: KirinoObservationID(
        source: KirinoSourceID(value: observation.source.value),
        acquisition_epoch: observation.acquisitionEpoch),
      service: KirinoServiceID(
        source: KirinoSourceID(value: service.sourceID.value), value: service.value),
      request_revision: requestRevision, module_revision: moduleRevision,
      download_id: downloadID, transaction_id: transactionID,
      pid: pid, module_id: moduleID, component_tag: componentTag,
      data_event_id: dataEventID, wire_version: wireVersion)
  }
  /// Identity excludes `transactionID`: a DII update that leaves the module unchanged
  /// reports the current transaction for the same module.
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.observation == rhs.observation && lhs.service == rhs.service
      && lhs.requestRevision == rhs.requestRevision
      && lhs.moduleRevision == rhs.moduleRevision && lhs.downloadID == rhs.downloadID
      && lhs.pid == rhs.pid && lhs.moduleID == rhs.moduleID
      && lhs.componentTag == rhs.componentTag && lhs.dataEventID == rhs.dataEventID
      && lhs.wireVersion == rhs.wireVersion
  }
  public func hash(into hasher: inout Hasher) {
    hasher.combine(observation)
    hasher.combine(service)
    hasher.combine(requestRevision)
    hasher.combine(moduleRevision)
    hasher.combine(downloadID)
    hasher.combine(pid)
    hasher.combine(moduleID)
    hasher.combine(componentTag)
    hasher.combine(dataEventID)
    hasher.combine(wireVersion)
  }
}
public struct BroadcastResourceKey: Sendable, Hashable {
  public let module: BroadcastModuleKey
  public let ordinal: Int
}
public struct BroadcastHeaderValue: Sendable, Hashable {
  public let bytes: Data
  private let storage: InformationStorage
  public var utf8: String? { String(data: bytes, encoding: .utf8) }
  public var isEmpty: Bool { bytes.isEmpty }
  init(bytes: Data, storage: InformationStorage) {
    self.bytes = bytes
    self.storage = storage
  }
  public static func == (lhs: Self, rhs: Self) -> Bool { lhs.bytes == rhs.bytes }
  public func hash(into hasher: inout Hasher) { hasher.combine(bytes) }
}
public struct BroadcastMIMEParameter: Sendable, Hashable {
  public let name, value: BroadcastHeaderValue
}
public enum BroadcastMIMEObservation: Sendable, Equatable {
  case missing, malformed
  case available(type: String, subtype: String)
}
public struct BroadcastResourceMetadata: Sendable, Hashable {
  public let key: BroadcastResourceKey
  public let byteCount: Int
  public let contentType, contentLocation, locator: BroadcastHeaderValue?
  public let parameters: [BroadcastMIMEParameter]
  private let storage: InformationStorage
  init(
    key: BroadcastResourceKey, byteCount: Int,
    contentType: BroadcastHeaderValue?, contentLocation: BroadcastHeaderValue?,
    locator: BroadcastHeaderValue?, parameters: [BroadcastMIMEParameter],
    storage: InformationStorage
  ) {
    self.key = key
    self.byteCount = byteCount
    self.contentType = contentType
    self.contentLocation = contentLocation
    self.locator = locator
    self.parameters = parameters
    self.storage = storage
  }
  public var mime: BroadcastMIMEObservation {
    guard let contentType else { return .missing }
    guard let text = contentType.utf8 else { return .malformed }
    let parts = text.split(separator: "/", omittingEmptySubsequences: false)
    let excluded: Set<UInt8> = Set("()<>@,;:\\\"/[]?={} \t".utf8)
    guard parts.count == 2,
      parts.allSatisfy({
        !$0.isEmpty && $0.utf8.allSatisfy { $0 >= 33 && $0 < 127 && !excluded.contains($0) }
      })
    else { return .malformed }
    return .available(type: String(parts[0]), subtype: String(parts[1]))
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.key == rhs.key && lhs.byteCount == rhs.byteCount && lhs.contentType == rhs.contentType
      && lhs.contentLocation == rhs.contentLocation && lhs.locator == rhs.locator
      && lhs.parameters == rhs.parameters
  }
  public func hash(into hasher: inout Hasher) {
    hasher.combine(key)
    hasher.combine(byteCount)
    hasher.combine(contentType)
    hasher.combine(contentLocation)
    hasher.combine(locator)
    hasher.combine(parameters)
  }
}
public struct BroadcastResource: Sendable {
  public let metadata: BroadcastResourceMetadata
  private let owner: NativeBroadcastBundle
  private let storage: InformationStorage
  init(
    metadata: BroadcastResourceMetadata, owner: NativeBroadcastBundle,
    storage: InformationStorage
  ) {
    self.metadata = metadata
    self.owner = owner
    self.storage = storage
  }
  public var key: BroadcastResourceKey { metadata.key }
  public var byteCount: Int { metadata.byteCount }
  /// The Data may be a slice. Use startIndex or withUnsafeBytes for indexing.
  public func copyBody() throws -> Data {
    var resource: OpaquePointer?
    try broadcastStatus(kirino_module_bundle_resource(owner.handle, key.ordinal, &resource))
    guard let resource else { throw BroadcastAccessError.stale }
    defer { kirino_resource_release(resource) }
    var pointer: UnsafePointer<UInt8>?
    var count = 0
    try broadcastStatus(kirino_resource_bytes(resource, &pointer, &count))
    guard count == metadata.byteCount else { throw BroadcastAccessError.stale }
    if count == 0 { return Data() }
    let storage = try owner.reserveCopy(count + informationCopyPrefix)
    let value = informationData(pointer: pointer, count: count, storage: storage)
    owner.work.copiedBody(count)
    return value
  }
}
public struct BroadcastModuleSnapshot: Sendable {
  public let key: BroadcastModuleKey
  public let resources: [BroadcastResource]
  private let storage: InformationStorage
  init(key: BroadcastModuleKey, resources: [BroadcastResource], storage: InformationStorage) {
    self.key = key
    self.resources = resources
    self.storage = storage
  }
}

public struct BroadcastInformation: OptionSet, Sendable, Hashable {
  public let rawValue: UInt32
  public init(rawValue: UInt32) { self.rawValue = rawValue }
  public static let catalog = Self(rawValue: UInt32(KIRINO_BROADCAST_CATALOG))
  public static let resources = Self(rawValue: UInt32(KIRINO_BROADCAST_RESOURCES))
  public static let raw = Self(rawValue: UInt32(KIRINO_BROADCAST_RAW))
  public static let events = Self(rawValue: UInt32(KIRINO_BROADCAST_EVENTS))
}
public struct BroadcastRequest: Sendable, Equatable {
  public var information: BroadcastInformation
  public var services: [UInt16]
  public var componentTags: [UInt8]
  public var rawPIDs: [UInt16]
  public init(
    information: BroadcastInformation = [.catalog, .resources], services: [UInt16] = [],
    componentTags: [UInt8] = [], rawPIDs: [UInt16] = []
  ) {
    self.information = information
    self.services = services
    self.componentTags = componentTags
    self.rawPIDs = rawPIDs
  }
  public static let disabled = Self(information: [])
  var valid: Bool {
    information.rawValue & ~15 == 0 && services.count <= 16 && componentTags.count <= 64
      && rawPIDs.count <= 64 && rawPIDs.allSatisfy { $0 < 0x1fff }
  }
  func withNative<T>(_ body: (inout KirinoBroadcastRequest) throws -> T) rethrows -> T {
    try services.withUnsafeBufferPointer { services in
      try componentTags.withUnsafeBufferPointer { components in
        try rawPIDs.withUnsafeBufferPointer { pids in
          var native = KirinoBroadcastRequest(
            mask: information.rawValue, services: services.baseAddress,
            service_count: services.count, component_tags: components.baseAddress,
            component_count: components.count, raw_pids: pids.baseAddress,
            raw_pid_count: pids.count)
          return try body(&native)
        }
      }
    }
  }
}
public struct BroadcastStamp: Sendable, Equatable {
  public let observation: AcquisitionIdentity
  public let contentRevision, stateRevision, requestRevision: UInt64
  init(_ value: KirinoBroadcastStamp) {
    observation = AcquisitionIdentity(value.observation)
    contentRevision = value.content_revision
    stateRevision = value.state_revision
    requestRevision = value.request_revision
  }
}
public struct BroadcastCursor: @unchecked Sendable, Equatable {
  let native: KirinoBroadcastCursor
  public var observation: AcquisitionIdentity { AcquisitionIdentity(native.observation) }
  public var requestRevision: UInt64 { native.request_revision }
  public var nextSequence: UInt64 { native.next_sequence }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.observation == rhs.observation && lhs.requestRevision == rhs.requestRevision
      && lhs.nextSequence == rhs.nextSequence && lhs.native.journal == rhs.native.journal
      && lhs.native.filter_identity == rhs.native.filter_identity
      && lhs.native.loss_revision == rhs.native.loss_revision
      && lhs.native.resynchronizing == rhs.native.resynchronizing
  }
}
public struct BroadcastGap: Sendable, Equatable {
  public let reasons: UInt32
  public let lostSequenceRange: ClosedRange<UInt64>?
  public let firstAvailableSequence, lastAvailableSequence: UInt64
  init(_ value: KirinoBroadcastGap) {
    reasons = value.reasons
    lostSequenceRange =
      value.has_lost_range ? value.first_lost_sequence...value.last_lost_sequence : nil
    firstAvailableSequence = value.first_available_sequence
    lastAvailableSequence = value.last_available_sequence
  }
}
public enum BroadcastModuleState: Sendable, Equatable {
  case available, pending, stale, limited, unsupported, disabled
  init(_ state: KirinoBroadcastAccessState) {
    switch state {
    case KIRINO_BROADCAST_ACCESS_AVAILABLE: self = .available
    case KIRINO_BROADCAST_ACCESS_PENDING: self = .pending
    case KIRINO_BROADCAST_ACCESS_LIMITED: self = .limited
    case KIRINO_BROADCAST_ACCESS_UNSUPPORTED: self = .unsupported
    case KIRINO_BROADCAST_ACCESS_DISABLED: self = .disabled
    default: self = .stale
    }
  }
}
public struct BroadcastModuleMetadataSnapshot: Sendable {
  public let key: BroadcastModuleKey
  public let state: BroadcastModuleState
  public let reasons: UInt32
  public let metadataRevision: UInt64
  public let resourceCount: Int
  public let resources: BroadcastCollection<BroadcastResourceMetadata>
}
public struct BroadcastSnapshot: Sendable {
  public let stamp: BroadcastStamp
  public let requested, observed: BroadcastInformation
  public let catalogState, resourceState, eventState, rawState: InformationState
  public let catalog: BroadcastCatalog?
  public let modules: BroadcastCollection<BroadcastModuleMetadataSnapshot>
  /// Full reads include all components; deltas include complete changed components.
  public let diis: BroadcastCollection<BroadcastDIISnapshot>
  public let cursor: BroadcastCursor
  public let gap: BroadcastGap
  public let requiresResynchronization: Bool
  let storage: InformationStorage?
}
public struct BroadcastDelta: Sendable {
  public let snapshot: BroadcastSnapshot
  public let deletedModules: BroadcastCollection<BroadcastModuleKey>
  /// Component deletion is distinct from an accepted DII with no modules.
  public let deletedDIIs: BroadcastCollection<BroadcastDIIIdentity>
}
/// An immutable view of an owned collection. Iteration does not copy native
/// payloads; map/Array conversion is an explicit consumer allocation.
public struct BroadcastCollection<Value: Sendable>: RandomAccessCollection, @unchecked Sendable {
  public typealias Index = Int
  public let count: Int
  private let value: (Int) -> Value
  private var storage: InformationStorage? = nil
  init(count: Int, value: @escaping (Int) -> Value) {
    self.count = count
    self.value = value
  }
  init(_ values: [Value], storage: InformationStorage? = nil) {
    count = values.count
    value = { values[$0] }
    self.storage = storage
  }
  public var startIndex: Int { 0 }
  public var endIndex: Int { count }
  public subscript(index: Int) -> Value {
    precondition(index >= 0 && index < count)
    return value(index)
  }
}
