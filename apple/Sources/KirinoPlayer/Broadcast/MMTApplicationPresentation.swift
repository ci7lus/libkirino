// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public struct MMTApplicationEventSelection: Sendable, Equatable {
  public let generalTags: Set<UInt8>
  public let nptReferenceTag: UInt8?
  public init(generalTags: Set<UInt8> = [], nptReferenceTag: UInt8? = nil) {
    self.generalTags = generalTags
    self.nptReferenceTag = nptReferenceTag
  }
}

public struct MMTApplicationPresentationLimits: Sendable {
  public let maxHistory, maxControlBytes, maxResourceBytes: Int
  public let maxPendingEvents, maxDeliveries, maxSubscriptions: Int
  public init(
    maxHistory: Int = 64, maxControlBytes: Int = 8 * 1024 * 1024,
    maxResourceBytes: Int = 32 * 1024 * 1024, maxPendingEvents: Int = 64,
    maxDeliveries: Int = 64, maxSubscriptions: Int = 8
  ) {
    self.maxHistory = maxHistory
    self.maxControlBytes = maxControlBytes
    self.maxResourceBytes = maxResourceBytes
    self.maxPendingEvents = maxPendingEvents
    self.maxDeliveries = maxDeliveries
    self.maxSubscriptions = maxSubscriptions
  }
  func validate() throws {
    guard (1...4096).contains(maxHistory), maxControlBytes > 0, maxResourceBytes > 0,
      (1...4096).contains(maxPendingEvents), (2...4096).contains(maxDeliveries),
      (1...8).contains(maxSubscriptions)
    else { throw MMTApplicationDataError.invalidSelection }
  }
  var native: KirinoMMTApplicationLimits {
    .init(
      max_history: maxHistory, max_retained_bytes: maxControlBytes,
      max_resource_bytes: maxResourceBytes)
  }
}

public struct MMTApplicationLayoutRegion: Sendable, Equatable {
  public let number, left, top, right, bottom, layerOrder: UInt8
  init(_ v: KirinoMMTApplicationLayoutRegionView) {
    number = v.region_number
    left = v.left_top_pos_x
    top = v.left_top_pos_y
    right = v.right_down_pos_x
    bottom = v.right_down_pos_y
    layerOrder = v.layer_order
  }
}
public struct MMTApplicationLayoutDevice: Sendable, Equatable {
  public let layoutNumber, deviceID: UInt8
  public let regions: [MMTApplicationLayoutRegion]
  init(_ v: KirinoMMTApplicationLayoutDeviceView) {
    layoutNumber = v.layout_number
    deviceID = v.device_id
    regions = nativeValues(v.regions, v.region_count).map(MMTApplicationLayoutRegion.init)
  }
}
public struct MMTApplicationLayout: Sendable {
  public let wireVersion: UInt8
  public let incarnation, completionSourceOffset: UInt64
  public let devices: [MMTApplicationLayoutDevice]
  public let backgroundColorRGB: UInt32?
  public let presentationState: ProgramProjectionState
  public let selectedLayoutNumber, selectedDeviceID, selectedRegionNumber: UInt8?
  init(
    _ v: KirinoMMTApplicationLayoutView, devices: [MMTApplicationLayoutDevice]? = nil,
    projection: KirinoMMTApplicationProjectionView? = nil
  ) {
    wireVersion = v.wire_version
    incarnation = v.incarnation
    completionSourceOffset = v.completion_offset
    self.devices =
      devices ?? nativeValues(v.devices, v.device_count).map(MMTApplicationLayoutDevice.init)
    backgroundColorRGB = v.has_background_color ? v.background_color_rgb : nil
    presentationState =
      projection.map { ProgramProjectionState(rawValue: $0.layout_state.rawValue) ?? .unknown }
      ?? .unknown
    selectedLayoutNumber = projection?.device?.pointee.layout_number
    selectedDeviceID = projection?.device?.pointee.device_id
    selectedRegionNumber = projection?.region?.pointee.region_number
  }
}

public enum MMTApplicationPresentationStatus: Sendable, Equatable {
  case pending, available, unknown, stale
}
public struct MMTApplicationPresentationState: Sendable {
  public let status: MMTApplicationPresentationStatus
  public let reason: ProgramProjectionReason
  public let service: PlaybackServiceID?
  public let observation: AcquisitionIdentity?
  public let presentationEpoch: UInt64
  public let route: MMTApplicationRoute?
  public let ait: MMTApplicationAIT?
  public let directories: [MMTApplicationDirectory]
  public let layout: MMTApplicationLayout?
  public let resourceError: MMTApplicationDataError?
  static func pending(epoch: UInt64) -> Self {
    .init(
      status: .pending, service: nil, observation: nil, presentationEpoch: epoch,
      route: nil, ait: nil, directories: [], layout: nil, resourceError: nil)
  }
  static func unavailable(
    epoch: UInt64, state: ProgramProjectionState, reason: ProgramProjectionReason
  ) -> Self {
    let status: MMTApplicationPresentationStatus =
      state == .stale
      ? .stale
      : (reason == .noEvidence || reason == .noClock || reason == .noUTC
        || reason == .outsideCoverage ? .pending : .unknown)
    return .init(
      status: status, reason: reason, service: nil, observation: nil,
      presentationEpoch: epoch, route: nil, ait: nil, directories: [], layout: nil,
      resourceError: nil)
  }
  init(
    native v: KirinoMMTApplicationStateView, observation: KirinoObservationID,
    presentationEpoch: UInt64, recording: Bool, applications: [MMTApplication]? = nil,
    directories: [MMTApplicationDirectory]? = nil,
    layoutDevices: [MMTApplicationLayoutDevice]? = nil,
    projection: KirinoMMTApplicationProjectionView? = nil
  ) {
    status = v.has_ait ? .available : .pending
    let projectedReason =
      projection.flatMap { ProgramProjectionReason(rawValue: $0.reason.rawValue) } ?? .noEvidence
    reason = v.has_ait ? .none : projectedReason == .none ? .noEvidence : projectedReason
    service = PlaybackServiceID(v.service)
    self.observation = AcquisitionIdentity(observation)
    self.presentationEpoch = presentationEpoch
    route = v.has_route ? MMTApplicationRoute(v.route) : nil
    ait =
      v.has_ait
      ? .init(
        receipt: .init(native: v.receipt, presentationEpoch: presentationEpoch),
        applications: applications
          ?? nativeValues(v.applications, v.application_count).map {
            MMTApplication($0, recording: recording)
          }) : nil
    self.directories =
      directories
      ?? nativeValues(v.directories, v.directory_count).map {
        MMTApplicationDirectory($0, presentationEpoch: presentationEpoch)
      }
    layout = v.layout.map {
      MMTApplicationLayout($0.pointee, devices: layoutDevices, projection: projection)
    }
    resourceError =
      v.resource_status == KIRINO_OK ? nil : MMTApplicationDataError(v.resource_status)
  }
  private init(
    status: MMTApplicationPresentationStatus, reason: ProgramProjectionReason = .noEvidence,
    service: PlaybackServiceID?, observation: AcquisitionIdentity?,
    presentationEpoch: UInt64, route: MMTApplicationRoute?, ait: MMTApplicationAIT?,
    directories: [MMTApplicationDirectory], layout: MMTApplicationLayout?,
    resourceError: MMTApplicationDataError?
  ) {
    self.status = status
    self.reason = reason
    self.service = service
    self.observation = observation
    self.presentationEpoch = presentationEpoch
    self.route = route
    self.ait = ait
    self.directories = directories
    self.layout = layout
    self.resourceError = resourceError
  }
}
public struct MMTApplicationPresentationChange: Sendable {
  public enum Kind: Sendable { case route, ait, directory, layout }
  public let kind: Kind
  public let sequence: UInt64
  public let state: MMTApplicationPresentationState
}
public struct MMTApplicationSignalReceipt: Sendable {
  let native: KirinoMMTApplicationSignalReceipt
  public let presentationEpoch: UInt64
  public var observation: AcquisitionIdentity { AcquisitionIdentity(native.observation) }
  public var service: PlaybackServiceID { PlaybackServiceID(native.service) }
  public var tag: UInt8 { native.tag }
  public var packetID: UInt16 { native.source_packet }
  public var tableVersion: UInt8 { native.wire_version }
  public var incarnation: UInt64 { native.incarnation }
  public var routeGeneration: UInt64 { native.route_generation }
  public var completionSourceOffset: UInt64 { native.completion_offset }
}
public struct MMTApplicationEvent: Sendable {
  public let signal: MMTApplicationSignalReceipt
  public let application: MMTApplicationReceipt
  public let dataEventID, messageID, messageVersion, type, timeMode: UInt8
  public let groupID, rawMessageID: UInt16
  public let timeValue: UInt64
  public let privateData: Data
  init(_ payload: MMTApplicationEventPayload, application: MMTApplicationReceipt) {
    signal = .init(native: payload.receipt, presentationEpoch: application.presentationEpoch)
    self.application = application
    dataEventID = payload.dataEventID
    messageID = payload.messageID
    messageVersion = payload.messageVersion
    type = payload.type
    timeMode = payload.timeMode
    groupID = payload.groupID
    rawMessageID = payload.rawMessageID
    timeValue = payload.timeValue
    privateData = payload.privateData
  }
}
public struct MMTViewerParticipation: Sendable {
  public let signal: MMTApplicationSignalReceipt
  public let dataEventID: UInt8
  public let groupID: UInt16
}
public struct MMTApplicationUnsupportedSignal: Sendable {
  public enum Reason: Sendable {
    case timeMode(UInt8)
    case nptScale(UInt8)
    case nptReference
  }
  public let signal: MMTApplicationSignalReceipt
  public let reason: Reason
  public let rawTime: UInt64
}
public enum MMTApplicationPresentationGap: Sendable, Equatable {
  case historyLost, queueOverflow, pendingLimit, presentationChanged, acquisitionChanged
}
public enum MMTApplicationPresentationDelivery: Sendable {
  case baseline(MMTApplicationPresentationState)
  case changes([MMTApplicationPresentationChange])
  case resourcesChanged([MMTApplicationDirectoryResourceChange])
  case event(MMTApplicationEvent)
  case viewerParticipation(MMTViewerParticipation)
  case unsupported(MMTApplicationUnsupportedSignal)
  case gap(MMTApplicationPresentationGap)
}

/// Application data for the selected service at its presented position.
/// The client owns execution, permissions, HTTP retrieval and rendering.
public final class MMTApplicationPresentationObservation: AsyncSequence, @unchecked Sendable {
  public typealias Element = MMTApplicationPresentationDelivery
  public struct AsyncIterator: AsyncIteratorProtocol {
    let observation: MMTApplicationPresentationObservation
    var lease: MMTApplicationPresentationIteratorLease?
    public mutating func next() async throws -> Element? {
      try Task.checkCancellation()
      if lease == nil { lease = try await observation.coordinator.subscribe() }
      return try await lease?.mailbox.next()
    }
  }
  public func makeAsyncIterator() -> AsyncIterator { .init(observation: self) }
  let id: UUID
  private let receptionLock = NSLock()
  private var transition: Task<Void, Never>?
  private var receptionStorage: MMTApplicationReception
  var reception: MMTApplicationReception { receptionLock.withLock { receptionStorage } }
  private let limits: MMTApplicationPresentationLimits
  let coordinator: MMTApplicationPresentationCoordinator
  let lifetime: MMTApplicationPresentationLifetime
  private let onCancel: @Sendable () async -> Void
  init(
    id: UUID = UUID(), epoch: UInt64 = 1, limits: MMTApplicationPresentationLimits = .init(),
    recording: Bool = false,
    clock: @escaping @Sendable (Bool) async -> MMTApplicationPresentationClock?,
    onCancel: @escaping @Sendable () async -> Void
  ) throws {
    try limits.validate()
    self.id = id
    self.onCancel = onCancel
    self.limits = limits
    let lifetime = MMTApplicationPresentationLifetime()
    self.lifetime = lifetime
    lifetime.begin(epoch)
    let reception = try MMTApplicationReception(id: id, limits: limits.native, onCancel: onCancel)
    self.receptionStorage = reception
    coordinator = MMTApplicationPresentationCoordinator(
      limits: limits, epoch: epoch, reception: reception,
      lifetime: lifetime, recording: recording, clock: clock)
    Task { [coordinator] in await coordinator.start() }
  }
  deinit {
    lifetime.cancel()
    reception.finish()
    let coordinator = coordinator
    Task { await coordinator.close() }
  }
  func resetPresentation(epoch: UInt64, retainingReception: Bool = false) {
    guard lifetime.canRead else { return }
    lifetime.begin(epoch)
    do {
      let next: MMTApplicationReception
      if retainingReception {
        next = reception
      } else {
        next = try MMTApplicationReception(id: id, limits: limits.native, onCancel: onCancel)
        let previous = receptionLock.withLock {
          let old = receptionStorage
          receptionStorage = next
          return old
        }
        previous.finish()
      }
      receptionLock.withLock {
        let previous = transition
        let coordinator = coordinator
        transition = Task {
          await previous?.value
          await coordinator.resetPresentation(
            epoch: epoch, reception: next, retainingReception: retainingReception)
        }
      }
    } catch { finish(.limited) }
  }
  func endPresentation() {
    let epoch = lifetime.presentationEpoch
    let transition = receptionLock.withLock { self.transition }
    Task { [coordinator] in
      await transition?.value
      await coordinator.endPresentation(expectedEpoch: epoch)
    }
  }
  /// Updates general event tags and the independent NPT reference tag.
  /// An equal selection leaves subscription state unchanged. Continuing tags retain
  /// pending events and delivery deduplication. Removed tags cancel their pending events.
  /// Newly added or re-added tags start at the current reception cursor without replay.
  /// Changing the reference tag reevaluates pending NPT events at the next presented point.
  public func setEventSelection(_ selection: MMTApplicationEventSelection) async throws {
    try await coordinator.setEventSelection(selection)
  }
  public func cancel() async {
    lifetime.cancel()
    reception.finish()
    await coordinator.close()
    await onCancel()
  }
  func finish(_ error: MMTApplicationDataError? = nil) {
    lifetime.cancel(error)
    reception.finish(error)
    Task { [coordinator] in await coordinator.close(error) }
  }
  public func isCurrent(_ receipt: MMTApplicationReceipt) async -> Bool {
    guard lifetime.matches(receipt.presentationEpoch) else { return false }
    let current = await coordinator.isCurrent(receipt)
    return lifetime.matches(receipt.presentationEpoch) && current
  }
  public func isCurrent(_ receipt: MMTApplicationResourceReceipt) async -> Bool {
    guard lifetime.matches(receipt.presentationEpoch) else { return false }
    let current = await coordinator.isCurrent(receipt)
    return lifetime.matches(receipt.presentationEpoch) && current
  }
  public func resource(
    path: String, in scope: MMTApplicationResourceScope, timeout: Duration = .seconds(2)
  ) async throws -> MMTApplicationResource {
    let deadline = ContinuousClock.now.advanced(by: timeout)
    while true {
      try Task.checkCancellation()
      guard lifetime.canRead else { throw lifetime.failure ?? .cancelled }
      guard lifetime.matches(scope.presentationEpoch) else { throw MMTApplicationDataError.stale }
      if let resource = try await coordinator.resource(path: path, scope: scope) {
        guard lifetime.matches(scope.presentationEpoch) else { throw MMTApplicationDataError.stale }
        return resource
      }
      if lifetime.atEnd { throw MMTApplicationDataError.unavailableAtEnd }
      guard ContinuousClock.now < deadline else { throw MMTApplicationDataError.timedOut }
      try await Task.sleep(for: .milliseconds(10))
    }
  }
}
