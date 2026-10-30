// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

final class NativeBroadcastCatalog: @unchecked Sendable {
  let handle: OpaquePointer
  private let isBaseline: Bool
  let view: KirinoBroadcastSnapshotView
  private let overhead: InformationStorage
  init(retaining handle: OpaquePointer) throws {
    var lease: OpaquePointer?
    try broadcastStatus(kirino_broadcast_snapshot_reserve_copied_bytes(handle, 512, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    overhead = InformationStorage(adopting: lease)
    kirino_broadcast_snapshot_retain(handle)
    self.handle = handle
    isBaseline = false
    view = kirino_broadcast_snapshot_view(handle)!.pointee
  }
  init(baseline handle: OpaquePointer) throws {
    var lease: OpaquePointer?
    try broadcastStatus(kirino_broadcast_baseline_reserve_copied_bytes(handle, 512, &lease))
    guard let lease, let view = kirino_broadcast_baseline_view(handle)?.pointee.catalog else {
      throw BroadcastAccessError.limited
    }
    overhead = InformationStorage(adopting: lease)
    kirino_broadcast_baseline_retain(handle)
    self.handle = handle
    isBaseline = true
    self.view = view.pointee
  }
  deinit {
    if isBaseline {
      kirino_broadcast_baseline_release(handle)
    } else {
      kirino_broadcast_snapshot_release(handle)
    }
  }
  func reserve(_ count: Int) throws -> InformationStorage {
    var lease: OpaquePointer?
    try broadcastStatus(
      isBaseline
        ? kirino_broadcast_baseline_reserve_copied_bytes(handle, count, &lease)
        : kirino_broadcast_snapshot_reserve_copied_bytes(handle, count, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    return InformationStorage(adopting: lease)
  }
}
public struct BroadcastBytes: @unchecked Sendable {
  private let owner: NativeBroadcastCatalog
  private let pointer: UnsafePointer<UInt8>?
  public let count: Int
  init(_ pointer: UnsafePointer<UInt8>?, _ count: Int, _ owner: NativeBroadcastCatalog) {
    self.pointer = pointer
    self.count = count
    self.owner = owner
  }
  public func copy() throws -> Data {
    guard count > 0 else { return Data() }
    return informationData(
      pointer: pointer, count: count, storage: try owner.reserve(count + informationCopyPrefix))
  }
}
public struct BroadcastCatalogDescriptor: Sendable {
  public let tag: UInt8
  public let bytes: BroadcastBytes
  init(_ value: KirinoBroadcastDescriptorView, _ owner: NativeBroadcastCatalog) {
    tag = value.tag
    bytes = BroadcastBytes(value.bytes, value.size, owner)
  }
}
private func broadcastDescriptors(
  _ pointer: UnsafePointer<KirinoBroadcastDescriptorView>?, _ count: Int,
  _ owner: NativeBroadcastCatalog
) -> BroadcastCollection<BroadcastCatalogDescriptor> {
  BroadcastCollection(count: count) { BroadcastCatalogDescriptor(pointer![$0], owner) }
}
public struct BroadcastCatalog: Sendable {
  private let owner: NativeBroadcastCatalog
  public var revision: UInt64 { owner.view.catalog_revision }
  init(_ owner: NativeBroadcastCatalog) { self.owner = owner }
  public var services: BroadcastCollection<BroadcastCatalogService> {
    BroadcastCollection(count: owner.view.service_count) {
      BroadcastCatalogService(value: owner.view.services![$0], owner: owner)
    }
  }
  public var networks: BroadcastCollection<BroadcastNetwork> {
    BroadcastCollection(count: owner.view.bit_count) {
      BroadcastNetwork(value: owner.view.bits![$0], owner: owner)
    }
  }
}
public struct BroadcastCatalogService: @unchecked Sendable {
  let value: KirinoBroadcastServiceView
  let owner: NativeBroadcastCatalog
  public var serviceID: UInt16 { value.service_id }
  public var pmtPID: UInt16 { value.pmt_pid }
  public var originalNetworkID: UInt16? {
    value.has_original_network_id ? value.original_network_id : nil
  }
  public var version: UInt8 { value.version }
  public var descriptors: BroadcastCollection<BroadcastCatalogDescriptor> {
    broadcastDescriptors(value.descriptors, value.descriptor_count, owner)
  }
  public var components: BroadcastCollection<BroadcastComponent> {
    BroadcastCollection(count: value.component_count) {
      BroadcastComponent(value: value.components![$0], owner: owner)
    }
  }
}
public struct BroadcastComponent: @unchecked Sendable {
  let value: KirinoBroadcastComponentView
  let owner: NativeBroadcastCatalog
  public var service: PlaybackServiceID { PlaybackServiceID(value.service) }
  public var pid: UInt16 { value.pid }
  public var streamType: UInt8 { value.stream_type }
  public var componentTag: UInt8? { value.has_component_tag ? value.component_tag : nil }
  public var dataComponentID: UInt16? {
    value.has_data_component_id ? value.data_component_id : nil
  }
  public var bxml: BroadcastBXML? { value.bxml.present ? BroadcastBXML(value: value.bxml) : nil }
  public var dataContent: BroadcastDataContent? {
    value.data_content.present
      ? BroadcastDataContent(value: value.data_content, owner: owner) : nil
  }
  public var descriptors: BroadcastCollection<BroadcastCatalogDescriptor> {
    broadcastDescriptors(value.descriptors, value.descriptor_count, owner)
  }
}
public struct BroadcastBXML: @unchecked Sendable {
  let value: KirinoBroadcastBXMLView
  public var entryPoint: Bool { value.entry_point }
  public var hasEntryInfo: Bool { value.has_entry_info }
  public var hasCarouselInfo: Bool { value.has_carousel_info }
  public var transmissionFormat: UInt8 { value.transmission_format }
  public var dataEventID: UInt8 { value.data_event_id }
  public var startPriority: UInt8 { value.start_priority }
  public var eventSection: Bool { value.event_section }
  public var onDemandRetrieval: Bool { value.on_demand_retrieval }
  public var fileStorable: Bool { value.file_storable }
  public var autoStart: Bool { value.auto_start }
  public var useXML: Bool { value.use_xml }
  public var defaultVersion: Bool { value.default_version }
  public var independent: Bool { value.independent }
  public var styleForTV: Bool { value.style_for_tv }
  public var documentResolution: UInt8 { value.document_resolution }
  public var bmlMajorVersion: UInt16 { value.bml_major_version }
  public var bmlMinorVersion: UInt16 { value.bml_minor_version }
  public var bxmlMajorVersion: UInt16? { value.has_bxml_version ? value.bxml_major_version : nil }
  public var bxmlMinorVersion: UInt16? { value.has_bxml_version ? value.bxml_minor_version : nil }
}
public struct BroadcastDataContent: @unchecked Sendable {
  let value: KirinoBroadcastDataContentView
  let owner: NativeBroadcastCatalog
  public var valid: Bool { value.valid }
  public var dataComponentID: UInt16 { value.data_component_id }
  public var entryComponent: UInt8 { value.entry_component }
  public var selector: BroadcastBytes? {
    value.has_selector ? BroadcastBytes(value.selector_bytes, value.selector_size, owner) : nil
  }
  public var selectorParsed: Bool { value.selector_parsed }
  public var selectorIssues: UInt32 { value.selector_issues }
  public var transmissionFormat: UInt8 { value.transmission_format }
  public var documentResolution: UInt8 { value.document_resolution }
  public var autoStart: Bool { value.auto_start }
  public var useXML: Bool { value.use_xml }
  public var defaultVersion: Bool { value.default_version }
  public var independent: Bool { value.independent }
  public var styleForTV: Bool { value.style_for_tv }
  public var bmlMajorVersion: UInt16? { value.has_bml_version ? value.bml_major_version : nil }
  public var bmlMinorVersion: UInt16? { value.has_bml_version ? value.bml_minor_version : nil }
  public var bxmlMajorVersion: UInt16? { value.has_bxml_version ? value.bxml_major_version : nil }
  public var bxmlMinorVersion: UInt16? { value.has_bxml_version ? value.bxml_minor_version : nil }
  public var carousels: BroadcastCollection<BroadcastCarousel> {
    BroadcastCollection(count: value.carousel_count) {
      BroadcastCarousel(value: value.carousels![$0])
    }
  }
}
public struct BroadcastCarousel: @unchecked Sendable {
  let value: KirinoBroadcastCarouselView
  public var componentTag: UInt8 { value.component_tag }
  public var stored: Bool { value.stored }
  public var eventSection: Bool { value.event_section }
  public var componentSize: UInt32? { value.has_component_size ? value.component_size : nil }
  public var transactionID: UInt32? { value.has_transaction_id ? value.transaction_id : nil }
  public var timeoutDII: UInt32? { value.has_timeout_dii ? value.timeout_dii : nil }
  public var leakRate: UInt32? { value.has_leak_rate ? value.leak_rate : nil }
  public var dataEventCount: UInt32? { value.has_data_event_count ? value.data_event_count : nil }
  public var moduleCount: UInt32? { value.has_module_count ? value.module_count : nil }
  public var resourceCount: UInt32? { value.has_resource_count ? value.resource_count : nil }
  public var compressedSize: UInt32? { value.has_compressed_size ? value.compressed_size : nil }
}
public struct BroadcastNetwork: @unchecked Sendable {
  let value: KirinoBroadcastBITView
  let owner: NativeBroadcastCatalog
  public var originalNetworkID: UInt16 { value.original_network_id }
  public var version: UInt8 { value.version }
  public var broadcastViewPropriety: Bool { value.broadcast_view_propriety }
  public var descriptors: BroadcastCollection<BroadcastCatalogDescriptor> {
    broadcastDescriptors(value.network_descriptors, value.network_descriptor_count, owner)
  }
  public var broadcasters: BroadcastCollection<BroadcastBroadcaster> {
    BroadcastCollection(count: value.broadcaster_count) {
      BroadcastBroadcaster(value: value.broadcasters![$0], owner: owner)
    }
  }
}
public struct BroadcastBroadcaster: @unchecked Sendable {
  let value: KirinoBroadcastBroadcasterView
  let owner: NativeBroadcastCatalog
  public var broadcasterID: UInt8 { value.broadcaster_id }
  public var name: BroadcastBytes? {
    value.has_name ? BroadcastBytes(value.name.raw, value.name.raw_size, owner) : nil
  }
  public var nameUTF8: BroadcastBytes? {
    value.has_name
      ? BroadcastBytes(
        value.name.utf8.map { UnsafeRawPointer($0).assumingMemoryBound(to: UInt8.self) },
        value.name.utf8_size, owner) : nil
  }
  public var nameComplete: Bool { value.name.complete }
  public var nameInvalidCount: Int { value.name.invalid_count }
  public var issues: UInt32 { value.issues }
  public var descriptors: BroadcastCollection<BroadcastCatalogDescriptor> {
    broadcastDescriptors(value.descriptors, value.descriptor_count, owner)
  }
  public var services: BroadcastCollection<BroadcastBITService> {
    BroadcastCollection(count: value.service_count) {
      BroadcastBITService(
        serviceID: value.services![$0].service_id,
        serviceType: value.services![$0].service_type)
    }
  }
  public var terrestrial: BroadcastCollection<BroadcastTerrestrial> {
    BroadcastCollection(count: value.terrestrial_count) {
      BroadcastTerrestrial(value: value.terrestrial![$0], owner: owner)
    }
  }
}
public struct BroadcastBITService: Sendable {
  public let serviceID: UInt16
  public let serviceType: UInt8
}
public struct BroadcastAffiliation: Sendable {
  public let originalNetworkID: UInt16
  public let broadcasterID: UInt8
}
public struct BroadcastTerrestrial: @unchecked Sendable {
  let value: KirinoBroadcastTerrestrialView
  let owner: NativeBroadcastCatalog
  public var descriptorOrdinal: UInt16 { value.descriptor_ordinal }
  public var broadcasterType: UInt8 { value.broadcaster_type }
  public var layoutDecoded: Bool { value.layout_decoded }
  public var terrestrialID: UInt16? { value.has_terrestrial_id ? value.terrestrial_id : nil }
  public var affiliationIDs: BroadcastBytes {
    BroadcastBytes(value.affiliation_ids, value.affiliation_count, owner)
  }
  public var privateBytes: BroadcastBytes {
    BroadcastBytes(value.private_bytes, value.private_size, owner)
  }
  public var broadcasters: BroadcastCollection<BroadcastAffiliation> {
    BroadcastCollection(count: value.broadcaster_count) {
      BroadcastAffiliation(
        originalNetworkID: value.broadcasters![$0].original_network_id,
        broadcasterID: value.broadcasters![$0].broadcaster_id)
    }
  }
}
