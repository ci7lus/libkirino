// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct TSSignallingSubject: Sendable, Equatable {
  public let originalNetworkID, transportStreamID, serviceID: UInt16
}
public struct MMTSignallingSubject: Sendable, Equatable {
  public let context: MMTContext
  public let originalNetworkID, tlvStreamID, serviceID: UInt16
}
public enum BroadcastSubject: Sendable, Equatable {
  case unknown
  case ts(TSSignallingSubject)
  case mmt(MMTSignallingSubject)
  init(_ value: KirinoSISubjectView, storage: InformationStorage? = nil) {
    switch value.kind {
    case KIRINO_TRANSPORT_TS:
      let key = value.value.ts
      self = .ts(
        .init(
          originalNetworkID: key.original_network_id,
          transportStreamID: key.transport_stream_id, serviceID: key.service_id))
    case KIRINO_TRANSPORT_MMT:
      let key = value.value.mmt
      self = .mmt(
        .init(
          context: MMTContext(key.context, storage: storage),
          originalNetworkID: key.original_network_id, tlvStreamID: key.tlv_stream_id,
          serviceID: key.service_id))
    default: self = .unknown
    }
  }
}
public enum BroadcastSignallingSource: Sendable, Equatable {
  case unknown
  case ts(pid: UInt16)
  case mmt(context: MMTContext, packetID: UInt16)
  init(_ value: KirinoSISourceView, storage: InformationStorage? = nil) {
    switch value.kind {
    case KIRINO_TRANSPORT_TS: self = .ts(pid: value.value.ts.pid)
    case KIRINO_TRANSPORT_MMT:
      self = .mmt(
        context: MMTContext(value.value.mmt.context, storage: storage),
        packetID: value.value.mmt.packet_id)
    default: self = .unknown
    }
  }
}
public enum BroadcastServiceAssociation: Sendable, Equatable {
  case unresolved
  case bound(PlaybackServiceID)
  case ambiguous
  public var serviceID: PlaybackServiceID? {
    if case .bound(let service) = self { return service }
    return nil
  }
  init(_ value: KirinoSIAssociationView) {
    switch value.state {
    case KIRINO_SI_ASSOCIATION_BOUND: self = .bound(PlaybackServiceID(value.service))
    case KIRINO_SI_ASSOCIATION_AMBIGUOUS: self = .ambiguous
    default: self = .unresolved
    }
  }
}
public struct TSServiceInformation: Sendable, Equatable {
  public let transportStreamID, serviceID: UInt16
}
public struct MMTServiceInformation: Sendable, Equatable {
  public let context: MMTContext
  public let packageID: Data
  private let storage: InformationStorage?
  init(context: MMTContext, packageID: Data, storage: InformationStorage? = nil) {
    self.context = context
    self.packageID = packageID
    self.storage = storage
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.context == rhs.context && lhs.packageID == rhs.packageID
  }
}
public enum ServiceTransport: Sendable, Equatable {
  case unknown
  case ts(TSServiceInformation)
  case mmt(MMTServiceInformation)
  init(_ value: KirinoServiceTransportView, storage: InformationStorage? = nil) {
    switch value.kind {
    case KIRINO_TRANSPORT_TS:
      self = .ts(
        .init(
          transportStreamID: value.value.ts.transport_stream_id,
          serviceID: value.value.ts.service_id))
    case KIRINO_TRANSPORT_MMT:
      let key = value.value.mmt
      self = .mmt(
        .init(
          context: MMTContext(key.context, storage: storage),
          packageID: informationData(
            pointer: key.package_id.data, count: key.package_id.size, storage: storage),
          storage: storage))
    default: self = .unknown
    }
  }
}
