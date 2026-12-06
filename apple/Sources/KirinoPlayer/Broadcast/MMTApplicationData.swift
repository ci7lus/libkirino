// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

public enum MMTApplicationDataError: Error, Sendable, Equatable {
  case notActive, unsupported, cancelled, stale, limited, absent, timedOut, invalidPath,
    invalidSelection, unavailableAtEnd
  case nativeStatus(Int32)

  init(_ status: KirinoStatus) {
    switch status {
    case KIRINO_UNSUPPORTED: self = .unsupported
    case KIRINO_CANCELLED: self = .cancelled
    case KIRINO_SOURCE_CHANGED: self = .stale
    case KIRINO_LIMIT, KIRINO_NO_MEMORY: self = .limited
    default: self = .nativeStatus(Int32(status.rawValue))
    }
  }
}

public enum MMTApplicationEntry: Sendable, Equatable {
  case broadcast(baseDirectory: String, initialPath: String)
  case http(url: String)
}

public struct MMTApplicationProfile: Sendable, Equatable {
  public let id: UInt16
  public let major, minor, micro: UInt8

  init(_ view: KirinoMMTApplicationProfileView) {
    id = view.id
    major = view.major
    minor = view.minor
    micro = view.micro
  }
}

public struct MMTApplicationPermissionRule: Sendable, Equatable {
  public let bitmap: UInt16
  /// An empty list covers all managed URLs.
  public let managedURLs: [String]

  init(_ view: KirinoMMTApplicationPermissionView) {
    bitmap = view.bitmap
    managedURLs = nativeValues(view.managed_urls, view.managed_url_count).map(mmtApplicationString)
  }
}

public enum MMTApplicationPermissions: Sendable, Equatable {
  case missing, invalid
  case declared([MMTApplicationPermissionRule])
}

public enum MMTApplicationVisibility: UInt8, Sendable, Equatable {
  case invisible = 0
  case applicationsOnly = 1
  case reserved = 2
  case usersAndApplications = 3
}

public struct MMTApplicationDescriptorFields: Sendable, Equatable {
  public let visibility: MMTApplicationVisibility
  public let serviceBound: Bool
  public let applicationPriority: UInt8
  public let presentApplicationPriority: Bool
  public let profiles: [MMTApplicationProfile]

  init(_ view: KirinoMMTApplicationDescriptorView) {
    visibility = MMTApplicationVisibility(rawValue: view.visibility)!
    serviceBound = view.service_bound
    applicationPriority = view.application_priority
    presentApplicationPriority = view.present_application_priority
    profiles = nativeValues(view.profiles, view.profile_count).map(MMTApplicationProfile.init)
  }
}

public enum MMTApplicationDescriptor: Sendable, Equatable {
  case missing, invalid
  case declared(MMTApplicationDescriptorFields)
}

public enum MMTApplicationRecordingSupport: Sendable, Equatable {
  case supported, unsupported
}

public struct MMTApplication: Sendable, Equatable {
  public let organizationID: UInt16
  public let applicationID: UInt32
  public let controlCode: UInt8
  public let descriptor: MMTApplicationDescriptor
  public let recordingSupport: MMTApplicationRecordingSupport
  public let permissions: MMTApplicationPermissions
  /// An unusable entry does not suppress the control code or permission facts.
  public let entry: MMTApplicationEntry?

  init(_ view: KirinoMMTApplicationView, recording: Bool = false) {
    organizationID = view.organization_id
    applicationID = view.application_id
    controlCode = view.control_code
    switch view.descriptor.state {
    case KIRINO_MMT_APPLICATION_DESCRIPTOR_MISSING: descriptor = .missing
    case KIRINO_MMT_APPLICATION_DESCRIPTOR_DECLARED:
      descriptor = .declared(MMTApplicationDescriptorFields(view.descriptor))
    default: descriptor = .invalid
    }
    recordingSupport =
      view.recording_support == KIRINO_MMT_APPLICATION_RECORDING_SUPPORTED
      ? .supported : .unsupported
    switch view.permission_state {
    case KIRINO_MMT_APPLICATION_PERMISSION_MISSING: permissions = .missing
    case KIRINO_MMT_APPLICATION_PERMISSION_DECLARED:
      permissions = .declared(
        nativeValues(view.permissions, view.permission_count).map(MMTApplicationPermissionRule.init)
      )
    default: permissions = .invalid
    }
    if recording && recordingSupport == .unsupported {
      entry = nil
      return
    }
    switch view.entry.kind {
    case KIRINO_MMT_APPLICATION_ENTRY_BROADCAST:
      let broadcast = view.entry.value.broadcast
      entry = .broadcast(
        baseDirectory: mmtApplicationString(broadcast.base_directory),
        initialPath: mmtApplicationString(broadcast.initial_path))
    case KIRINO_MMT_APPLICATION_ENTRY_HTTP:
      entry = .http(url: mmtApplicationString(view.entry.value.http_url))
    default: entry = nil
    }
  }
}

public struct MMTApplicationEventRoute: Sendable, Equatable {
  public let tag: UInt8
  public let packetID: UInt16
}

public struct MMTApplicationRoute: Sendable, Equatable {
  public let context: MMTContext
  public let flowGeneration: UInt64
  public let aitPacketID: UInt16
  public let eventRoutes: [MMTApplicationEventRoute]
  public let dtMessageFlag: Bool
  public let dtPacketID: UInt16?
  public let dtIncarnation: UInt64
  /// Raw MPT nibble, including reserved values. 0 = 1920×1080, 1 = 3840×2160, 2 = 7680×4320.
  public let documentResolution: UInt8

  init(_ view: KirinoMMTApplicationRouteView) {
    context = MMTContext(view.context)
    flowGeneration = view.flow_generation
    aitPacketID = view.ait_packet
    let r = view.event_routes
    eventRoutes = [r.0, r.1, r.2, r.3, r.4, r.5, r.6, r.7, r.8, r.9]
      .prefix(min(10, view.event_route_count)).map { .init(tag: $0.tag, packetID: $0.packet) }
    dtMessageFlag = view.dt_message_flag
    dtPacketID = view.has_dt_packet ? view.dt_packet : nil
    dtIncarnation = view.dt_incarnation
    documentResolution = view.document_resolution
  }
}

public struct MMTApplicationReceipt: Sendable {
  let native: KirinoMMTApplicationReceipt
  let presentationEpoch: UInt64
  init(native: KirinoMMTApplicationReceipt, presentationEpoch: UInt64 = 0) {
    self.native = native
    self.presentationEpoch = presentationEpoch
  }
  public var wireVersion: UInt8 { native.wire_version }
  public var incarnation: UInt64 { native.ait_incarnation }
}

public struct MMTApplicationAIT: Sendable {
  public let receipt: MMTApplicationReceipt
  public let applications: [MMTApplication]
}

public struct MMTApplicationResourceScope: Sendable, Hashable {
  let native: KirinoMMTApplicationResourceScope
  let presentationEpoch: UInt64
  init(native: KirinoMMTApplicationResourceScope, presentationEpoch: UInt64 = 0) {
    self.native = native
    self.presentationEpoch = presentationEpoch
  }
  public static func == (a: Self, b: Self) -> Bool {
    let x = a.native
    let y = b.native
    return a.presentationEpoch == b.presentationEpoch && x.collector_id == y.collector_id
      && x.request_revision == y.request_revision
      && x.observation.source.value == y.observation.source.value
      && x.observation.acquisition_epoch == y.observation.acquisition_epoch
      && x.service.source.value == y.service.source.value && x.service.value == y.service.value
      && x.dt_incarnation == y.dt_incarnation && x.directory_incarnation == y.directory_incarnation
      && x.directory_index == y.directory_index
  }
  public func hash(into hasher: inout Hasher) {
    hasher.combine(presentationEpoch)
    hasher.combine(native.collector_id)
    hasher.combine(native.request_revision)
    hasher.combine(native.observation.source.value)
    hasher.combine(native.observation.acquisition_epoch)
    hasher.combine(native.service.source.value)
    hasher.combine(native.service.value)
    hasher.combine(native.dt_incarnation)
    hasher.combine(native.directory_incarnation)
    hasher.combine(native.directory_index)
  }
}

public struct MMTApplicationDirectory: Sendable {
  public let scope: MMTApplicationResourceScope
  public let baseDirectory: String

  init(_ view: KirinoMMTApplicationDirectoryView, presentationEpoch: UInt64 = 0) {
    scope = MMTApplicationResourceScope(native: view.scope, presentationEpoch: presentationEpoch)
    baseDirectory = mmtApplicationString(view.base_directory)
  }
}

public struct MMTApplicationResourceReceipt: Sendable {
  let native: KirinoMMTApplicationResourceReceipt
  let presentationEpoch: UInt64
  init(native: KirinoMMTApplicationResourceReceipt, presentationEpoch: UInt64 = 0) {
    self.native = native
    self.presentationEpoch = presentationEpoch
  }
}

public struct MMTApplicationResource: Sendable {
  public let receipt: MMTApplicationResourceReceipt
  public let contentType: String
  public var byteCount: Int { storage.bytes.size }
  /// A copy owned by the caller. The retained resource remains readable after it expires.
  public var body: Data {
    withUnsafeBytes { Data($0) }
  }

  /// Borrows the retained broadcast bytes for the duration of the closure.
  public func withUnsafeBytes<T>(_ body: (UnsafeRawBufferPointer) throws -> T) rethrows -> T {
    try withExtendedLifetime(storage) {
      try body(UnsafeRawBufferPointer(start: storage.bytes.data, count: storage.bytes.size))
    }
  }

  private let storage: MMTApplicationResourceStorage

  init(adopting handle: OpaquePointer, presentationEpoch: UInt64 = 0) throws {
    guard let view = kirino_mmt_application_resource_view(handle)?.pointee else {
      kirino_mmt_application_resource_release(handle)
      throw MMTApplicationDataError.stale
    }
    storage = MMTApplicationResourceStorage(handle: handle, bytes: view.body)
    receipt = MMTApplicationResourceReceipt(
      native: view.receipt, presentationEpoch: presentationEpoch)
    contentType = mmtApplicationString(view.content_type)
  }
}

private final class MMTApplicationResourceStorage: @unchecked Sendable {
  let handle: OpaquePointer
  let bytes: KirinoBytesView

  init(handle: OpaquePointer, bytes: KirinoBytesView) {
    self.handle = handle
    self.bytes = bytes
  }

  deinit { kirino_mmt_application_resource_release(handle) }
}

struct MMTApplicationState: Sendable {
  public let service: PlaybackServiceID
  public let observation: AcquisitionIdentity
  public let route: MMTApplicationRoute?
  public let ait: MMTApplicationAIT?
  public let directories: [MMTApplicationDirectory]
  /// Failure to retain a control publication. The next valid update can recover.
  public let publicationError: MMTApplicationDataError?
  /// Resource acquisition can fail independently of AIT publication.
  public let resourceError: MMTApplicationDataError?

  init(
    _ view: KirinoMMTApplicationStateView, observation: KirinoObservationID, status: KirinoStatus
  ) {
    service = PlaybackServiceID(view.service)
    self.observation = AcquisitionIdentity(observation)
    route = view.has_route ? MMTApplicationRoute(view.route) : nil
    ait =
      view.has_ait
      ? MMTApplicationAIT(
        receipt: MMTApplicationReceipt(native: view.receipt),
        applications: nativeValues(view.applications, view.application_count).map {
          MMTApplication($0)
        }) : nil
    directories = nativeValues(view.directories, view.directory_count).map {
      MMTApplicationDirectory($0)
    }
    publicationError = status == KIRINO_OK ? nil : MMTApplicationDataError(status)
    resourceError =
      view.resource_status == KIRINO_OK ? nil : MMTApplicationDataError(view.resource_status)
  }
}

struct MMTApplicationChange: Sendable {
  public enum Kind: Sendable, Equatable {
    case route, ait, directory
    case unknown(UInt32)
  }

  public let kind: Kind
  public let sequence: UInt64
  public let state: MMTApplicationState

  init(_ view: KirinoMMTApplicationChangeView, observation: KirinoObservationID) {
    switch view.kind {
    case KIRINO_MMT_APPLICATION_ROUTE: kind = .route
    case KIRINO_MMT_APPLICATION_AIT: kind = .ait
    case KIRINO_MMT_APPLICATION_DIRECTORY: kind = .directory
    default: kind = .unknown(view.kind.rawValue)
    }
    sequence = view.sequence
    state = MMTApplicationState(view.state, observation: observation, status: KIRINO_OK)
  }
}

enum MMTApplicationGap: Sendable, Equatable {
  case historyLost, requestChanged, acquisitionChanged
  case publicationLost(MMTApplicationDataError)
  case unknown(UInt32)

  init(_ page: KirinoMMTApplicationPageView) {
    switch page.gap {
    case KIRINO_MMT_APPLICATION_HISTORY_LOST: self = .historyLost
    case KIRINO_MMT_APPLICATION_REQUEST_CHANGED: self = .requestChanged
    case KIRINO_MMT_APPLICATION_ACQUISITION_CHANGED: self = .acquisitionChanged
    case KIRINO_MMT_APPLICATION_PUBLICATION_LOST:
      self = .publicationLost(MMTApplicationDataError(page.status))
    default: self = .unknown(page.gap.rawValue)
    }
  }
}

enum MMTApplicationDelivery: Sendable {
  case baseline(MMTApplicationState)
  case changes([MMTApplicationChange])
  /// Discard any pending adoption and apply a fresh baseline on the next read.
  case gap(MMTApplicationGap)
}

func nativeValues<T>(_ data: UnsafePointer<T>?, _ count: Int) -> UnsafeBufferPointer<T> {
  UnsafeBufferPointer(start: data, count: count)
}

func mmtApplicationString(_ view: KirinoBytesView) -> String {
  String(decoding: nativeValues(view.data, view.size), as: UTF8.self)
}

private final class MMTApplicationWakeSignal {
  let source = DispatchSource.makeUserDataAddSource(queue: .global(qos: .userInitiated))
}

/// Live data broadcast for one selected MMT service. Each iterator reads the
/// journal in acceptance order, starting with an atomic baseline. The client
/// owns document retrieval, execution, permission decisions and rendering.
final class MMTApplicationReception: AsyncSequence, @unchecked Sendable {
  public typealias Element = MMTApplicationDelivery

  public struct AsyncIterator: AsyncIteratorProtocol {
    let observation: MMTApplicationReception
    private var subscription: UpdateSubscription?
    private var updates: AsyncStream<Void>.Iterator?
    private var cursor: KirinoMMTApplicationCursor?

    init(observation: MMTApplicationReception) {
      self.observation = observation
    }

    public mutating func next() async throws -> Element? {
      if updates == nil {
        let subscription = try observation.subscribe()
        self.subscription = subscription
        updates = subscription.stream.makeAsyncIterator()
      }
      var updatesEnded = false
      while true {
        try Task.checkCancellation()
        switch try observation.read(after: &cursor) {
        case .page(let page): return page
        case .end: return nil
        case .waiting:
          if updatesEnded { return nil }
          updatesEnded = await updates?.next() == nil
        }
      }
    }
  }

  public func makeAsyncIterator() -> AsyncIterator { AsyncIterator(observation: self) }

  let id: UUID
  let handle: OpaquePointer
  private let onCancel: @Sendable () async -> Void
  private let wake = MMTApplicationWakeSignal()
  private let lock = NSLock()
  private enum Phase {
    case pending, attached
    case ended(MMTApplicationDataError?)
  }
  private var phase = Phase.pending
  private var consumers: [UUID: AsyncStream<Void>.Continuation] = [:]

  init(
    id: UUID = UUID(), limits: KirinoMMTApplicationLimits? = nil,
    onCancel: @escaping @Sendable () async -> Void
  ) throws {
    self.id = id
    self.onCancel = onCancel
    var handle: OpaquePointer?
    let status: KirinoStatus
    if var limits {
      status = kirino_mmt_application_data_create(&limits, &handle)
    } else {
      status = kirino_mmt_application_data_create(nil, &handle)
    }
    guard status == KIRINO_OK, let handle else { throw MMTApplicationDataError(status) }
    self.handle = handle
    wake.source.setEventHandler { [weak self] in self?.announce() }
    wake.source.activate()
    kirino_mmt_application_data_set_wake(
      handle,
      { context in
        guard let context else { return }
        Unmanaged<MMTApplicationWakeSignal>.fromOpaque(context).takeUnretainedValue().source.add(
          data: 1)
      }, Unmanaged.passUnretained(wake).toOpaque())
  }

  deinit {
    // Native unregister waits for an in-flight callback before releasing its context.
    kirino_mmt_application_data_set_wake(handle, nil, nil)
    wake.source.cancel()
    kirino_mmt_application_data_release(handle)
  }

  /// Retires this observation and wakes its iterators and resource requests.
  public func cancel() async {
    finish()
    await onCancel()
  }

  var isPending: Bool {
    lock.withLock { if case .pending = phase { true } else { false } }
  }

  var isAttached: Bool { lock.withLock { if case .attached = phase { true } else { false } } }
  var hasEnded: Bool { lock.withLock { if case .ended = phase { true } else { false } } }
  var failure: MMTApplicationDataError? {
    lock.withLock { if case .ended(let error) = phase { error } else { nil } }
  }

  func attached() {
    lock.withLock {
      if case .pending = phase { phase = .attached }
    }
    announce()
  }

  func finish(_ error: MMTApplicationDataError? = nil) {
    let continuations = lock.withLock {
      if case .ended = phase { return [AsyncStream<Void>.Continuation]() }
      phase = .ended(error)
      let continuations = Array(consumers.values)
      consumers.removeAll()
      return continuations
    }
    for continuation in continuations { continuation.finish() }
  }

  /// Check again after retrieval and immediately before adopting an AIT entry.
  public func isCurrent(_ receipt: MMTApplicationReceipt) async -> Bool {
    lock.withLock {
      guard case .attached = phase else { return false }
      var native = receipt.native
      return kirino_mmt_application_data_is_current(handle, &native)
    }
  }

  /// Check again immediately before adopting a broadcast resource.
  public func isCurrent(_ receipt: MMTApplicationResourceReceipt) async -> Bool {
    resourceIsCurrent(receipt)
  }

  /// Reads a UTF-8 path relative to the scope's base directory. Strip any query
  /// or fragment from the entry path before calling. Waits only while the file
  /// is pending and fails if the directory or request expires.
  public func resource(
    path: String, in scope: MMTApplicationResourceScope,
    timeout: Duration = .seconds(5)
  ) async throws -> MMTApplicationResource {
    guard !path.isEmpty else { throw MMTApplicationDataError.invalidPath }
    let clock = ContinuousClock()
    let deadline = clock.now + timeout
    try Task.checkCancellation()
    guard clock.now < deadline else { throw MMTApplicationDataError.timedOut }
    let pathBytes = Array(path.utf8)
    let subscription = try subscribe()
    return try await withThrowingTaskGroup(of: MMTApplicationResource.self) { group in
      group.addTask {
        var iterator = subscription.stream.makeAsyncIterator()
        repeat {
          try Task.checkCancellation()
          if let resource = try self.readResource(path: pathBytes, in: scope) { return resource }
        } while await iterator.next() != nil
        try Task.checkCancellation()
        // A terminal wake also closes the stream; preserve its cause.
        if let resource = try self.readResource(path: pathBytes, in: scope) { return resource }
        throw MMTApplicationDataError.cancelled
      }
      group.addTask {
        try await clock.sleep(until: deadline)
        throw MMTApplicationDataError.timedOut
      }
      defer { group.cancelAll() }
      guard let resource = try await group.next() else { throw MMTApplicationDataError.cancelled }
      try Task.checkCancellation()
      guard clock.now < deadline else { throw MMTApplicationDataError.timedOut }
      try lock.withLock {
        if case .ended(let error) = phase { throw error ?? MMTApplicationDataError.cancelled }
        guard resourceIsCurrentLocked(resource.receipt) else { throw MMTApplicationDataError.stale }
      }
      return resource
    }
  }

  func directoryContents(prefix: String, in scope: MMTApplicationResourceScope) async throws
    -> MMTApplicationDirectoryContents
  {
    try Task.checkCancellation()
    let bytes = Array(prefix.utf8)
    let result = try lock.withLock {
      try requireDirectoryReception()
      var native = scope.native
      var result = KirinoMMTApplicationDirectoryResult()
      try checkDirectoryCall(
        bytes.withUnsafeBufferPointer {
          kirino_mmt_application_data_directory(handle, &native, $0.baseAddress, $0.count, &result)
        })
      return result
    }
    return try .init(adopting: result, presentationEpoch: scope.presentationEpoch)
  }

  func isCurrent(_ receipt: MMTApplicationDirectoryCacheReceipt) async -> Bool {
    lock.withLock { directoryIsCurrentLocked(receipt) }
  }

  func storeDirectory(
    prefix: String, in scope: MMTApplicationResourceScope,
    timeout: Duration = .seconds(5)
  ) async throws -> MMTApplicationDirectoryCache {
    try Task.checkCancellation()
    let clock = ContinuousClock()
    let deadline = ContinuousClock.now + timeout
    guard clock.now < deadline else { throw MMTApplicationDataError.timedOut }
    let bytes = Array(prefix.utf8)
    let subscription = try subscribe()
    return try await withThrowingTaskGroup(of: MMTApplicationDirectoryCache.self) { group in
      group.addTask {
        var iterator = subscription.stream.makeAsyncIterator()
        repeat {
          try Task.checkCancellation()
          if let cache = try self.readDirectoryCache(prefix: bytes, scope: scope) { return cache }
        } while await iterator.next() != nil
        try Task.checkCancellation()
        if let cache = try self.readDirectoryCache(prefix: bytes, scope: scope) { return cache }
        throw MMTApplicationDataError.cancelled
      }
      group.addTask {
        try await clock.sleep(until: deadline)
        throw MMTApplicationDataError.timedOut
      }
      defer { group.cancelAll() }
      guard let cache = try await group.next() else { throw MMTApplicationDataError.cancelled }
      try Task.checkCancellation()
      guard clock.now < deadline else { throw MMTApplicationDataError.timedOut }
      try lock.withLock {
        try requireDirectoryReception()
        guard directoryIsCurrentLocked(cache.receipt) else { throw MMTApplicationDataError.stale }
      }
      return cache
    }
  }
  private func requireDirectoryReception() throws {
    switch phase {
    case .attached: break
    case .pending: throw MMTApplicationDataError.stale
    case .ended(let error): throw error ?? MMTApplicationDataError.cancelled
    }
  }
  private func directoryIsCurrentLocked(_ receipt: MMTApplicationDirectoryCacheReceipt) -> Bool {
    guard case .attached = phase else { return false }
    return kirino_mmt_application_data_is_directory_current(handle, receipt.native)
  }
  private func readDirectoryCache(prefix: [UInt8], scope: MMTApplicationResourceScope) throws
    -> MMTApplicationDirectoryCache?
  {
    let result = try lock.withLock {
      try requireDirectoryReception()
      var native = scope.native
      var result = KirinoMMTApplicationDirectoryCacheResult()
      try checkDirectoryCall(
        prefix.withUnsafeBufferPointer {
          kirino_mmt_application_data_cache_directory(
            handle, &native, $0.baseAddress, $0.count, &result)
        })
      return result
    }
    return try adoptDirectoryCache(result, epoch: scope.presentationEpoch)
  }

  private func resourceIsCurrent(_ receipt: MMTApplicationResourceReceipt) -> Bool {
    lock.withLock { resourceIsCurrentLocked(receipt) }
  }

  private func resourceIsCurrentLocked(_ receipt: MMTApplicationResourceReceipt) -> Bool {
    guard case .attached = phase else { return false }
    var native = receipt.native
    return kirino_mmt_application_data_is_resource_current(handle, &native)
  }

  private func readResource(path: [UInt8], in scope: MMTApplicationResourceScope) throws
    -> MMTApplicationResource?
  {
    let result: KirinoMMTApplicationResourceResult? = try lock.withLock {
      switch phase {
      case .pending: throw MMTApplicationDataError.stale
      case .ended(let error): throw error ?? MMTApplicationDataError.cancelled
      case .attached: break
      }
      var native = scope.native
      var result = KirinoMMTApplicationResourceResult()
      let status = path.withUnsafeBufferPointer {
        kirino_mmt_application_data_resource(handle, &native, $0.baseAddress, $0.count, &result)
      }
      guard status == KIRINO_OK else {
        throw status == KIRINO_INVALID_DATA ? .invalidPath : MMTApplicationDataError(status)
      }
      return result
    }
    guard let result else { return nil }
    switch result.status {
    case KIRINO_MMT_APPLICATION_RESOURCE_PENDING: return nil
    case KIRINO_MMT_APPLICATION_RESOURCE_ABSENT: throw MMTApplicationDataError.absent
    case KIRINO_MMT_APPLICATION_RESOURCE_STALE: throw MMTApplicationDataError.stale
    case KIRINO_MMT_APPLICATION_RESOURCE_LIMITED: throw MMTApplicationDataError.limited
    case KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE:
      guard let handle = result.resource else { throw MMTApplicationDataError.stale }
      return try MMTApplicationResource(adopting: handle)
    default: throw MMTApplicationDataError.nativeStatus(Int32(result.status.rawValue))
    }
  }

  private enum Read {
    case waiting, end
    case page(Element)
  }

  private func read(after cursor: inout KirinoMMTApplicationCursor?) throws -> Read {
    let page: OpaquePointer? = try lock.withLock {
      switch phase {
      case .pending: return nil
      case .ended(let error):
        if let error { throw error }
        return nil
      case .attached: break
      }
      var page: OpaquePointer?
      let status: KirinoStatus
      if var after = cursor {
        status = kirino_mmt_application_data_read(handle, &after, &page)
      } else {
        status = kirino_mmt_application_data_read(handle, nil, &page)
      }
      if status == KIRINO_AGAIN { return nil }
      guard status == KIRINO_OK, let page else { throw MMTApplicationDataError(status) }
      return page
    }
    guard let page else { return try waitOrEnd() }
    defer { kirino_mmt_application_page_release(page) }
    guard let view = kirino_mmt_application_page_view(page)?.pointee else { return .end }
    if view.status == KIRINO_CANCELLED { return .end }

    let delivery: Element
    switch view.kind {
    case KIRINO_MMT_APPLICATION_BASELINE:
      cursor = view.next
      delivery = .baseline(
        MMTApplicationState(view.baseline, observation: view.next.observation, status: view.status))
    case KIRINO_MMT_APPLICATION_CHANGES:
      cursor = view.next
      delivery = .changes(
        nativeValues(view.changes, view.change_count).map {
          MMTApplicationChange($0, observation: view.next.observation)
        })
    case KIRINO_MMT_APPLICATION_GAP:
      cursor = nil
      delivery = .gap(MMTApplicationGap(view))
    default: throw MMTApplicationDataError.nativeStatus(Int32(view.kind.rawValue))
    }
    if case .end = try waitOrEnd() { return .end }
    return .page(delivery)
  }

  private func waitOrEnd() throws -> Read {
    try lock.withLock {
      guard case .ended(let error) = phase else { return .waiting }
      if let error { throw error }
      return .end
    }
  }

  private final class UpdateSubscription: Sendable {
    let stream: AsyncStream<Void>
    let onRelease: @Sendable () -> Void

    init(_ stream: AsyncStream<Void>, onRelease: @escaping @Sendable () -> Void) {
      self.stream = stream
      self.onRelease = onRelease
    }

    deinit { onRelease() }
  }

  private func subscribe() throws -> UpdateSubscription {
    let id = UUID()
    let (stream, continuation) = AsyncStream<Void>.makeStream(bufferingPolicy: .bufferingNewest(1))
    let registered = try lock.withLock {
      if case .ended = phase { return false }
      guard consumers.count < 8 else { throw MMTApplicationDataError.limited }
      consumers[id] = continuation
      return true
    }
    if !registered { continuation.finish() }
    return UpdateSubscription(stream) { [weak self] in
      self?.lock.withLock { _ = self?.consumers.removeValue(forKey: id) }
    }
  }

  private func announce() {
    for continuation in lock.withLock({ Array(consumers.values) }) { continuation.yield() }
  }
}
