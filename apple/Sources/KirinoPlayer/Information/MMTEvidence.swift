// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct MMTEvidenceAcquisition: Sendable {
  public let state: InformationState
  public let reasons: UInt32
  init(_ state: InformationState = .unobserved, reasons: UInt32? = nil) {
    self.state = state
    self.reasons = reasons ?? (state == .limited ? UInt32(KIRINO_ACQUISITION_REASON_LIMIT) : 0)
  }
  init(_ value: KirinoAcquisitionItem) {
    state = InformationState(value)
    reasons = value.reasons
  }
}
public struct MMTNetworkFlow: Sendable, Equatable {
  public let ipVersion: UInt8
  public let sourceAddress, destinationAddress: Data
  public let sourcePort, destinationPort: UInt16
  private let storage: InformationStorage?
  init(_ value: KirinoMMTNetworkFlow, _ storage: InformationStorage? = nil) {
    self.storage = storage
    ipVersion = value.ip_version
    let count = value.ip_version == 4 ? 4 : 16
    sourceAddress = withUnsafeBytes(of: value.source) {
      informationData(pointer: $0.baseAddress, count: count, storage: storage)
    }
    destinationAddress = withUnsafeBytes(of: value.destination) {
      informationData(pointer: $0.baseAddress, count: count, storage: storage)
    }
    sourcePort = value.source_port
    destinationPort = value.destination_port
  }
  public static func == (lhs: Self, rhs: Self) -> Bool {
    lhs.ipVersion == rhs.ipVersion && lhs.sourceAddress == rhs.sourceAddress
      && lhs.destinationAddress == rhs.destinationAddress && lhs.sourcePort == rhs.sourcePort
      && lhs.destinationPort == rhs.destinationPort
  }
}
public enum MMTContext: Sendable, Equatable {
  case hcfb(cid: UInt16)
  case ordinaryUDP(MMTNetworkFlow)
  init(_ value: KirinoMMTContextView, storage: InformationStorage? = nil) {
    switch value.kind {
    case KIRINO_MMT_CONTEXT_HCFB: self = .hcfb(cid: value.value.hcfb_cid)
    case KIRINO_MMT_CONTEXT_ORDINARY_UDP:
      self = .ordinaryUDP(MMTNetworkFlow(value.value.ordinary_udp, storage))
    default: preconditionFailure("Invalid native MMT context")
    }
  }
}
public struct MMTFlowBinding: Sendable {
  public let observation: AcquisitionIdentity?
  public let context: MMTContext
  public let flow: MMTNetworkFlow
  public let generation, observedOffset: UInt64
  private let storage: InformationStorage
  init(
    _ value: KirinoSIMMTFlowBindingView, _ observation: AcquisitionIdentity?,
    _ storage: InformationStorage
  ) {
    self.storage = storage
    self.observation = observation
    context = MMTContext(value.context, storage: storage)
    flow = MMTNetworkFlow(value.flow, storage)
    generation = value.generation
    observedOffset = value.observed_offset
  }
}
public struct MMTNTPObservation: Sendable {
  public let observation: AcquisitionIdentity?
  public let flow: MMTNetworkFlow
  public let version, mode, leapIndicator, stratum: UInt8
  public let referenceNTP, originNTP, receiveNTP, transmitNTP: UInt64
  public let observedOffset: UInt64
  private let storage: InformationStorage
  init(
    _ value: KirinoSIMMTNTPView, _ observation: AcquisitionIdentity?, _ storage: InformationStorage
  ) {
    self.storage = storage
    self.observation = observation
    flow = MMTNetworkFlow(value.flow, storage)
    version = value.version
    mode = value.mode
    leapIndicator = value.leap_indicator
    stratum = value.stratum
    referenceNTP = value.reference_ntp
    originNTP = value.origin_ntp
    receiveNTP = value.receive_ntp
    transmitNTP = value.transmit_ntp
    observedOffset = value.observed_offset
  }
}
public struct MMTClockOffset: Sendable {
  public let ticks: UInt16
  private let storage: InformationStorage
  init(_ ticks: UInt16, _ storage: InformationStorage) {
    self.ticks = ticks
    self.storage = storage
  }
}
public struct MMTMPUTimestamp: Sendable {
  public let mpuSequenceNumber: UInt32
  public let presentationNTP: UInt64
  private let storage: InformationStorage
  init(_ value: KirinoSIMMTMPUTimestampView, _ storage: InformationStorage) {
    self.storage = storage
    mpuSequenceNumber = value.mpu_sequence_number
    presentationNTP = value.presentation_ntp
  }
}
public struct MMTExtendedTimestamp: Sendable {
  public let mpuSequenceNumber: UInt32
  public let ptsOffsetType, leapIndicator: UInt8
  public let decodingTimeOffset: UInt16
  public let dtsPTSOffsets, ptsOffsets: [MMTClockOffset]
  public let uniformPTSOffsets: Bool
  private let storage: InformationStorage
  init(_ value: KirinoSIMMTExtendedTimestampView, _ storage: InformationStorage) {
    self.storage = storage
    mpuSequenceNumber = value.mpu_sequence_number
    ptsOffsetType = value.pts_offset_type
    leapIndicator = value.leap_indicator
    decodingTimeOffset = value.decoding_time_offset
    dtsPTSOffsets = buffer(value.dts_pts_offsets, value.dts_pts_offset_count).map {
      MMTClockOffset($0, storage)
    }
    ptsOffsets = buffer(value.pts_offsets, value.pts_offset_count).map {
      MMTClockOffset($0, storage)
    }
    uniformPTSOffsets = value.uniform_pts_offsets
  }
}
public struct MMTAssetTiming: Sendable {
  public let assetID: Data
  public let packetID: UInt16
  public let declaredTimescale: UInt32?
  public let timestamps: [MMTMPUTimestamp]
  public let extendedTimestamps: [MMTExtendedTimestamp]
  private let storage: InformationStorage
  init(_ value: KirinoSIMMTAssetTimingView, _ storage: InformationStorage) {
    self.storage = storage
    assetID = informationData(
      pointer: value.asset_id.data, count: value.asset_id.size, storage: storage)
    packetID = value.packet_id
    declaredTimescale = value.has_declared_timescale ? value.declared_timescale : nil
    timestamps = buffer(value.timestamps, value.timestamp_count).map {
      MMTMPUTimestamp($0, storage)
    }
    extendedTimestamps = buffer(value.extended_timestamps, value.extended_timestamp_count).map {
      MMTExtendedTimestamp($0, storage)
    }
  }
}
public struct MMTMPTObservation: Sendable {
  public let observation: AcquisitionIdentity?
  public let serviceID: PlaybackServiceID
  public let context: MMTContext
  public let packageID: Data
  public let sourcePacketID: UInt16
  public let version, mode: UInt8
  public let routeGeneration: UInt64?
  public let observedOffset: UInt64
  public let assets: [MMTAssetTiming]
  private let storage: InformationStorage
  init(
    _ value: KirinoSIMMTMPTEvidenceView, _ observation: AcquisitionIdentity?,
    _ storage: InformationStorage
  ) {
    self.storage = storage
    self.observation = observation
    serviceID = PlaybackServiceID(value.id)
    context = MMTContext(value.transport.value.mmt.context, storage: storage)
    let package = value.transport.value.mmt.package_id
    packageID = informationData(pointer: package.data, count: package.size, storage: storage)
    sourcePacketID = value.source_packet_id
    version = value.version
    mode = value.mode
    routeGeneration = value.route_generation == 0 ? nil : value.route_generation
    observedOffset = value.observed_offset
    assets = buffer(value.assets, value.asset_count).map { MMTAssetTiming($0, storage) }
  }
}

enum MMTEvidenceProjector {
  static func copy(
    _ si: OpaquePointer, summary: KirinoAcquisitionSummary,
    onRelease: (@Sendable () -> Void)? = nil
  ) -> MMTEvidenceSnapshot {
    guard let view = kirino_si_snapshot_mmt_evidence(si)?.pointee else {
      return .init(stamp: InformationStamp(summary), state: .unsupported)
    }
    let stamp = InformationStamp(summary, contentRevision: view.revision)
    var plan = InformationCopyPlan()
    plan.content(MMTFlowBinding.self, count: view.flow_binding_count)
    plan.content(MMTNetworkFlow.self, count: view.flow_binding_count)
    plan.content(MMTNTPObservation.self, count: view.ntp_observation_count)
    plan.content(MMTNetworkFlow.self, count: view.ntp_observation_count)
    for binding in buffer(view.flow_bindings, view.flow_binding_count) {
      plan.bytes(16)
      plan.bytes(16)
      plan.context(binding.context)
    }
    for _ in buffer(view.ntp_observations, view.ntp_observation_count) {
      plan.bytes(16)
      plan.bytes(16)
    }
    plan.content(MMTMPTObservation.self, count: view.mpt_observation_count)
    for mpt in buffer(view.mpt_observations, view.mpt_observation_count) {
      plan.transport(mpt.transport)
      plan.content(MMTAssetTiming.self, count: mpt.asset_count)
      for asset in buffer(mpt.assets, mpt.asset_count) {
        plan.bytes(asset.asset_id.size)
        plan.content(MMTMPUTimestamp.self, count: asset.timestamp_count)
        plan.content(MMTExtendedTimestamp.self, count: asset.extended_timestamp_count)
        for timing in buffer(asset.extended_timestamps, asset.extended_timestamp_count) {
          plan.content(MMTClockOffset.self, count: timing.dts_pts_offset_count)
          plan.content(MMTClockOffset.self, count: timing.pts_offset_count)
        }
      }
    }
    guard let storage = InformationStorage(si: si, bytes: plan.bytes, onRelease: onRelease) else {
      let (minimum, overflow) = plan.bytes.addingReportingOverflow(128)
      return .init(stamp: stamp, state: .limited, minimumCopyBytes: overflow ? Int.max : minimum)
    }
    let observation = stamp.observation
    return .init(
      stamp: stamp, routes: MMTEvidenceAcquisition(view.routes),
      ntp: MMTEvidenceAcquisition(view.ntp), mpt: MMTEvidenceAcquisition(view.mpt),
      flowBindings: buffer(view.flow_bindings, view.flow_binding_count).map {
        MMTFlowBinding($0, observation, storage)
      },
      ntpObservations: buffer(view.ntp_observations, view.ntp_observation_count).map {
        MMTNTPObservation($0, observation, storage)
      },
      mptObservations: buffer(view.mpt_observations, view.mpt_observation_count).map {
        MMTMPTObservation($0, observation, storage)
      },
      storage: storage)
  }
}
public final class MMTEvidenceSnapshot: Sendable {
  public let stamp: InformationStamp
  public let routes, ntp, mpt: MMTEvidenceAcquisition
  public let flowBindings: [MMTFlowBinding]
  public let ntpObservations: [MMTNTPObservation]
  public let mptObservations: [MMTMPTObservation]
  private let storage: InformationStorage?
  let minimumCopyBytes: Int
  init(
    stamp: InformationStamp = .init(), state: InformationState = .unobserved,
    routes: MMTEvidenceAcquisition? = nil, ntp: MMTEvidenceAcquisition? = nil,
    mpt: MMTEvidenceAcquisition? = nil, flowBindings: [MMTFlowBinding] = [],
    ntpObservations: [MMTNTPObservation] = [], mptObservations: [MMTMPTObservation] = [],
    storage: InformationStorage? = nil, minimumCopyBytes: Int = 0
  ) {
    self.stamp = stamp
    self.routes = routes ?? .init(state)
    self.ntp = ntp ?? .init(state)
    self.mpt = mpt ?? .init(state)
    self.flowBindings = flowBindings
    self.ntpObservations = ntpObservations
    self.mptObservations = mptObservations
    self.storage = storage
    self.minimumCopyBytes = minimumCopyBytes
  }
}
