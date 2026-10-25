// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct BroadcastDIIIdentity: Sendable, Hashable {
  public let observation: AcquisitionIdentity
  public let requestRevision: UInt64
  public let service: PlaybackServiceID
  public let pid: UInt16
  public let componentTag: UInt8
  init(_ value: KirinoBroadcastDIIComponentView) {
    observation = AcquisitionIdentity(value.observation)
    requestRevision = value.request_revision
    service = PlaybackServiceID(
      sourceID: PlaybackSourceID(value: value.service.source.value),
      value: value.service.value)
    pid = value.pid
    componentTag = value.component_tag
  }
}
public struct BroadcastDIIModule: Sendable {
  public let key: BroadcastModuleKey
  /// Transmitted wire size. Zero means the length is unknown.
  public let declaredSize: UInt32
}
public struct BroadcastDIISnapshot: Sendable {
  public let identity: BroadcastDIIIdentity
  public let serviceID: UInt16
  public let state: InformationState
  public let hasDII: Bool
  public let contentRevision: UInt64
  public let downloadID, transactionID: UInt32
  public let dataEventID: UInt8
  public let blockSize: UInt16
  public let returnToEntryFlag: Bool?
  /// Complete membership; authoritative when hasDII and state is available.
  public let modules: BroadcastCollection<BroadcastDIIModule>
}
final class NativeBroadcastDIIs: @unchecked Sendable {
  let handle: OpaquePointer
  let view: KirinoBroadcastDeltaView
  let storage: InformationStorage
  init(retaining handle: OpaquePointer) throws {
    let view = kirino_broadcast_delta_view(handle)!.pointee
    var lease: OpaquePointer?
    try broadcastStatus(
      kirino_broadcast_delta_reserve_copied_bytes(
        handle, 512 + view.dii_count * (MemoryLayout<BroadcastDIISnapshot>.stride + 96),
        &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    storage = InformationStorage(adopting: lease)
    kirino_broadcast_delta_retain(handle)
    self.handle = handle
    self.view = view
  }
  deinit { kirino_broadcast_delta_release(handle) }
  func snapshot(_ value: KirinoBroadcastDIIComponentView) -> BroadcastDIISnapshot {
    BroadcastDIISnapshot(
      identity: BroadcastDIIIdentity(value), serviceID: value.service_id,
      state: InformationState(value.acquisition), hasDII: value.has_dii,
      contentRevision: value.content_revision,
      downloadID: value.download_id, transactionID: value.transaction_id,
      dataEventID: value.data_event_id, blockSize: value.block_size,
      returnToEntryFlag: value.has_return_to_entry_flag ? value.return_to_entry_flag : nil,
      modules: BroadcastCollection(count: value.module_count) { [self] index in
        withExtendedLifetime(self) {
          let module = value.modules![index]
          return BroadcastDIIModule(
            key: BroadcastModuleKey(module.key), declaredSize: module.declared_size)
        }
      })
  }
  static func collections(_ handle: OpaquePointer?) throws -> (
    BroadcastCollection<BroadcastDIISnapshot>, BroadcastCollection<BroadcastDIIIdentity>
  ) {
    guard let handle, let view = kirino_broadcast_delta_view(handle),
      view.pointee.dii_count > 0
    else { return (BroadcastCollection([]), BroadcastCollection([])) }
    let owner = try NativeBroadcastDIIs(retaining: handle)
    var current: [BroadcastDIISnapshot] = []
    var deleted: [BroadcastDIIIdentity] = []
    for value in UnsafeBufferPointer(start: owner.view.diis, count: owner.view.dii_count) {
      if value.deleted {
        deleted.append(BroadcastDIIIdentity(value))
      } else {
        current.append(owner.snapshot(value))
      }
    }
    return (
      BroadcastCollection(current, storage: owner.storage),
      BroadcastCollection(deleted, storage: owner.storage)
    )
  }
}
