// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

actor MMTApplicationPresentationCoordinator {
  private let limits: MMTApplicationPresentationLimits
  private var reception: MMTApplicationReception?
  private let lifetime: MMTApplicationPresentationLifetime?
  private let recording: Bool
  private let clock: (@Sendable (Bool) async -> MMTApplicationPresentationClock?)?
  private var task: Task<Void, Never>?
  private var closed = false
  private var lifecycleRevision: UInt64 = 0
  private var mailboxes: [UUID: MMTApplicationPresentationMailbox] = [:]
  private var current = MMTApplicationPresentationState.pending(epoch: 1)
  private var projection: MMTApplicationNativeProjection?
  private var resourceScopes: [MMTApplicationResourceScope] = []
  private var resourceRevision: UInt64 = 0
  private var selection = MMTApplicationEventSelection()
  private var revalidatingReception = false
  private var subscriptionFloors: [UInt8: UInt64] = [:]
  private var eventScope: MMTApplicationRoute?
  private var eventScopeKnown = false
  private var eventScopeFloor: UInt64 = 0
  private var acknowledgedSequence: UInt64 = 0
  private var receiverSequence: UInt64 = 0, selectionFloor: UInt64 = 0, stateFloor: UInt64 = 0,
    signalFloor: UInt64 = 0
  private var pending: [UInt64: MMTApplicationPresentationEventCandidate] = [:]
  private var fired: Set<UInt64> = []
  private var stateSignature = ""
  private var firstUTC: Int64?
  private var acquisition: AcquisitionIdentity?
  init(
    limits: MMTApplicationPresentationLimits = .init(), epoch: UInt64 = 1,
    reception: MMTApplicationReception? = nil,
    lifetime: MMTApplicationPresentationLifetime? = nil, recording: Bool = false,
    clock: (@Sendable (Bool) async -> MMTApplicationPresentationClock?)? = nil
  ) {
    self.current = .pending(epoch: epoch)
    self.limits = limits
    self.reception = reception
    self.lifetime = lifetime
    self.recording = recording
    self.clock = clock
  }
  deinit { task?.cancel() }
  func start() {
    guard task == nil, !closed, reception != nil else { return }
    task = Task { [weak self] in
      while !Task.isCancelled {
        guard let self else { return }
        await self.poll()
        do { try await Task.sleep(for: .milliseconds(20)) } catch { return }
      }
    }
  }
  func subscribe() throws -> MMTApplicationPresentationIteratorLease {
    guard mailboxes.count < limits.maxSubscriptions else { throw MMTApplicationDataError.limited }
    let id = UUID()
    let mailbox = MMTApplicationPresentationMailbox(
      capacity: limits.maxDeliveries, byteCapacity: limits.maxControlBytes)
    mailbox.enqueue(.baseline(current), baseline: current)
    if closed { mailbox.close(drain: true) } else { mailboxes[id] = mailbox }
    return .init(mailbox) { [weak self] in Task { await self?.unsubscribe(id) } }
  }
  private func unsubscribe(_ id: UUID) { mailboxes.removeValue(forKey: id)?.close() }
  func close(_ error: MMTApplicationDataError? = nil, drain: Bool = false) {
    lifecycleRevision &+= 1
    closed = true
    task?.cancel()
    task = nil
    pending.removeAll()
    fired.removeAll()
    for mailbox in mailboxes.values { mailbox.close(error, drain: drain) }
    mailboxes.removeAll()
    if !drain { projection = nil }
  }
  func resetPresentation(
    epoch: UInt64, reception: MMTApplicationReception? = nil, retainingReception: Bool = false
  ) {
    guard lifetime?.canRead != false else { return }
    lifecycleRevision &+= 1
    if let reception { self.reception = reception }
    closed = false
    projection = nil
    stateFloor = 0
    firstUTC = nil
    revalidatingReception = retainingReception
    if !retainingReception {
      signalFloor = 0
      selectionFloor = 0
      acknowledgedSequence = 0
      subscriptionFloors.removeAll()
      receiverSequence = 0
      acquisition = nil
      eventScope = nil
      eventScopeKnown = false
      eventScopeFloor = 0
    }
    reset(
      .presentationChanged, baseline: .pending(epoch: epoch), retainingEvents: retainingReception)
    start()
  }
  func endPresentation(expectedEpoch: UInt64? = nil) async {
    let scope = current.presentationEpoch
    let revision = lifecycleRevision
    guard !closed, expectedEpoch == nil || expectedEpoch == scope,
      lifetime?.matches(scope) != false
    else { return }
    await poll(final: true)
    guard !closed, revision == lifecycleRevision, scope == current.presentationEpoch,
      lifetime?.end(ifEpoch: scope) != false
    else { return }
    close(drain: true)
  }
  func setEventSelection(_ value: MMTApplicationEventSelection) throws {
    guard value.generalTags.count <= 3 else { throw MMTApplicationDataError.invalidSelection }
    guard !closed else { throw MMTApplicationDataError.cancelled }
    guard value != selection else { return }
    let added = value.generalTags.subtracting(selection.generalTags)
    var start = receiverSequence
    if !added.isEmpty, let reception {
      var page: OpaquePointer?
      let status = kirino_mmt_application_data_read(reception.handle, nil, &page)
      guard status == KIRINO_OK, let page else { throw MMTApplicationDataError(status) }
      defer { kirino_mmt_application_page_release(page) }
      guard let view = kirino_mmt_application_page_view(page) else {
        throw MMTApplicationDataError.stale
      }
      start = view.pointee.next.sequence
    }
    pending = pending.filter { value.generalTags.contains($0.value.payload.receipt.tag) }
    subscriptionFloors = subscriptionFloors.filter { value.generalTags.contains($0.key) }
    for tag in added { subscriptionFloors[tag] = start }
    if value.nptReferenceTag != selection.nptReferenceTag {
      invalidatePendingNPTTiming()
    }
    selection = value
  }
  private func eventFloor(for tag: UInt8) -> UInt64 {
    max(selectionFloor, subscriptionFloors[tag] ?? 0)
  }
  private func emit(_ delivery: MMTApplicationPresentationDelivery) {
    for mailbox in mailboxes.values { mailbox.enqueue(delivery, baseline: current) }
  }
  private func invalidatePendingNPTTiming() {
    for (sequence, event) in pending where event.payload.timeMode == 2 {
      pending[sequence] = .init(
        payload: event.payload, activationMicroseconds: event.activationMicroseconds,
        targetMicroseconds: nil, unsupported: nil)
    }
  }
  private func reset(
    _ reason: MMTApplicationPresentationGap, baseline: MMTApplicationPresentationState,
    retainingEvents: Bool = false
  ) {
    current = baseline
    stateSignature = signature(baseline)
    if reason == .presentationChanged || reason == .acquisitionChanged {
      resourceScopes.removeAll()
      resourceRevision = 0
    }
    if retainingEvents { invalidatePendingNPTTiming() } else { pending.removeAll() }
    if !retainingEvents && (reason == .presentationChanged || reason == .acquisitionChanged) {
      fired.removeAll()
    }
    for mailbox in mailboxes.values { mailbox.reset(reason, baseline: current) }
  }
  private func signature(_ state: MMTApplicationPresentationState) -> String {
    let l = state.layout
    let dirs = state.directories.map {
      "\($0.scope.native.dt_incarnation):\($0.scope.native.directory_incarnation):\($0.scope.native.directory_index)"
    }.joined(separator: ",")
    return
      "\(state.status):\(state.reason):\(state.presentationEpoch):\(String(describing: state.observation)):\(String(describing: state.service)):\(String(describing: state.route)):\(state.ait?.receipt.incarnation ?? 0):\(dirs):\(l?.incarnation ?? 0):\(String(describing: l?.presentationState)):\(String(describing: l?.selectedLayoutNumber)):\(String(describing: l?.selectedDeviceID)):\(String(describing: l?.selectedRegionNumber)):\(String(describing: state.resourceError))"
  }
  private enum Action {
    case state(MMTApplicationPresentationStateCandidate)
    case event(MMTApplicationPresentationEventCandidate)
    case viewer(MMTApplicationPresentationViewerCandidate)
    case unsupported(MMTApplicationPresentationUnsupportedCandidate)
    var key: (Int64, Int, UInt64) {
      switch self {
      case .state(let v): (v.activationMicroseconds, 0, v.sequence)
      case .event(let v):
        (
          max(v.activationMicroseconds, v.targetMicroseconds ?? v.activationMicroseconds), 1,
          v.sequence
        )
      case .viewer(let v): (v.activationMicroseconds, 1, v.sequence)
      case .unsupported(let v): (v.activationMicroseconds, 1, v.sequence)
      }
    }
  }
  func accept(_ frame: MMTApplicationPresentationFrame) {
    guard !closed else { return }
    if frame.epoch != current.presentationEpoch {
      revalidatingReception = false
      projection = nil
      stateFloor = 0
      signalFloor = 0
      selectionFloor = 0
      acknowledgedSequence = 0
      subscriptionFloors.removeAll()
      acquisition = nil
      firstUTC = nil
      eventScope = nil
      eventScopeKnown = false
      eventScopeFloor = 0
      reset(.presentationChanged, baseline: .pending(epoch: frame.epoch))
    }
    if let observation = frame.latestState?.observation {
      if let acquisition, acquisition != observation {
        projection = nil
        stateFloor = 0
        signalFloor = 0
        eventScope = nil
        eventScopeKnown = false
        eventScopeFloor = 0
        reset(.acquisitionChanged, baseline: .pending(epoch: frame.epoch))
      }
      acquisition = observation
    }
    if frame.evictedThrough > acknowledgedSequence, acknowledgedSequence != 0 {
      stateFloor = frame.evictedThrough
      signalFloor = frame.evictedThrough
      selectionFloor = frame.receiverSequence
      reset(.historyLost, baseline: frame.latestState ?? .pending(epoch: frame.epoch))
    }
    if firstUTC == nil { firstUTC = frame.utcLowerMicroseconds }
    receiverSequence = max(receiverSequence, frame.receiverSequence)
    if let p = frame.projection { projection = p }
    if revalidatingReception, let latest = frame.latestState {
      // Revalidate against the effective state at this proof, without
      // replaying historical routes that could revoke retained events.
      advanceEventScope(latest, sequence: frame.projectedSequence)
      current = latest
      stateSignature = signature(latest)
      stateFloor = max(frame.projectedSequence, frame.states.map(\.sequence).max() ?? 0)
      revalidatingReception = false
      emit(.baseline(current))
    }
    for event in frame.events
    where event.sequence > max(eventFloor(for: event.payload.receipt.tag), eventScopeFloor)
      && selection.generalTags.contains(event.payload.receipt.tag)
      && !fired.contains(event.sequence)
    {
      let receipt = event.payload.receipt
      guard
        belongs(receipt, to: current) || frame.latestState.map({ belongs(receipt, to: $0) }) == true
          || frame.states.contains(where: { belongs(receipt, to: $0.state) })
      else { continue }
      pending[event.sequence] = event
    }
    if pending.count > limits.maxPendingEvents {
      stateFloor = frame.states.map(\.sequence).max() ?? stateFloor
      selectionFloor = receiverSequence
      signalFloor = receiverSequence
      reset(.pendingLimit, baseline: frame.latestState ?? current)
      return
    }
    var actions = frame.states.filter {
      $0.sequence > stateFloor && $0.activationMicroseconds <= frame.utcLowerMicroseconds
    }.map(Action.state)
    if !frame.paused {
      actions += pending.values.filter { v in
        if v.unsupported != nil { return v.activationMicroseconds <= frame.utcLowerMicroseconds }
        guard let target = v.targetMicroseconds else { return false }
        return max(target, v.activationMicroseconds) <= frame.utcLowerMicroseconds
      }.map(Action.event)
      actions += frame.viewers.filter {
        $0.sequence > signalFloor && $0.activationMicroseconds <= frame.utcLowerMicroseconds
          && $0.activationMicroseconds >= (firstUTC ?? .min)
      }.map(Action.viewer)
      actions += frame.unsupported.filter {
        $0.sequence > signalFloor && $0.activationMicroseconds <= frame.utcLowerMicroseconds
          && $0.activationMicroseconds >= (firstUTC ?? .min)
      }.map(Action.unsupported)
    }
    actions.sort { $0.key < $1.key }
    for action in actions {
      switch action {
      case .state(let v):
        stateFloor = max(stateFloor, v.sequence)
        let next = signature(v.state)
        if next != stateSignature {
          advanceEventScope(v.state, sequence: v.sequence)
          current = v.state
          stateSignature = next
          emit(.changes([.init(kind: v.kind, sequence: v.sequence, state: current)]))
        }
      case .event(let v):
        guard v.sequence > eventScopeFloor, pending[v.sequence] != nil,
          belongs(v.payload.receipt, to: current)
        else {
          pending.removeValue(forKey: v.sequence)
          continue
        }
        if let firstUTC, let target = v.targetMicroseconds,
          max(target, v.activationMicroseconds) < firstUTC
        {
          pending.removeValue(forKey: v.sequence)
          fired.insert(v.sequence)
          continue
        }
        if let reason = v.unsupported {
          emit(
            .unsupported(
              .init(
                signal: .init(native: v.payload.receipt, presentationEpoch: frame.epoch),
                reason: reason, rawTime: v.payload.timeValue)))
        } else if let ait = current.ait {
          emit(.event(.init(v.payload, application: ait.receipt)))
        } else {
          continue
        }
        pending.removeValue(forKey: v.sequence)
        fired.insert(v.sequence)
      case .viewer(let v):
        signalFloor = max(signalFloor, v.sequence)
        if belongs(v.value.signal.native, to: current) { emit(.viewerParticipation(v.value)) }
      case .unsupported(let v):
        signalFloor = max(signalFloor, v.sequence)
        if belongs(v.value.signal.native, to: current) { emit(.unsupported(v.value)) }
      }
    }
    if let latest = frame.latestState, signature(latest) != stateSignature {
      advanceEventScope(latest, sequence: frame.projectedSequence)
      current = latest
      stateSignature = signature(latest)
      emit(.changes([.init(kind: .layout, sequence: stateFloor, state: current)]))
    }
    if let latest = frame.latestState {
      publishResourceChanges(latest, revision: frame.resourceRevision)
    }
    acknowledgedSequence = max(
      acknowledgedSequence, frame.projectedSequence,
      frame.states.map(\.sequence).max() ?? 0, frame.events.map(\.sequence).max() ?? 0,
      signalFloor)
    // Only retained journal entries can be encountered again.
    fired = fired.filter { $0 > frame.evictedThrough }
  }
  private func publishResourceChanges(_ state: MMTApplicationPresentationState, revision: UInt64) {
    let next = state.directories.map(\.scope)
    let nextSet = Set(next)
    let previous = Set(resourceScopes)
    var changes = resourceScopes.filter { !nextSet.contains($0) }.map {
      MMTApplicationDirectoryResourceChange.withdrawn(scope: $0)
    }
    changes += next.filter { !previous.contains($0) || revision != resourceRevision }.map {
      .updated(scope: $0, revision: revision)
    }
    resourceScopes = next
    resourceRevision = revision
    if !changes.isEmpty { emit(.resourcesChanged(changes)) }
  }
  private func advanceEventScope(_ state: MMTApplicationPresentationState, sequence: UInt64) {
    let same: Bool
    if let old = eventScope, let next = state.route {
      same =
        old.context == next.context && old.flowGeneration == next.flowGeneration
        && old.aitPacketID == next.aitPacketID && old.eventRoutes == next.eventRoutes
    } else {
      same = eventScope == nil && state.route == nil
    }
    if !eventScopeKnown || !same { eventScopeFloor = max(eventScopeFloor, sequence) }
    eventScope = state.route
    eventScopeKnown = true
    pending = pending.filter {
      $0.key > eventScopeFloor && belongs($0.value.payload.receipt, to: state)
    }
  }
  private func belongs(
    _ receipt: KirinoMMTApplicationSignalReceipt, to state: MMTApplicationPresentationState
  ) -> Bool {
    guard let route = state.route,
      AcquisitionIdentity(receipt.observation) == state.observation,
      PlaybackServiceID(receipt.service) == state.service,
      receipt.route_generation == route.flowGeneration,
      MMTContext(receipt.context) == route.context
    else { return false }
    return route.eventRoutes.contains {
      $0.tag == receipt.tag && $0.packetID == receipt.source_packet
    }
  }
  func isCurrent(_ receipt: MMTApplicationReceipt) -> Bool {
    guard !closed || lifetime?.atEnd == true,
      receipt.presentationEpoch == current.presentationEpoch,
      let actual = current.ait?.receipt
    else { return false }
    let a = actual.native
    let b = receipt.native
    return a.collector_id == b.collector_id && a.request_revision == b.request_revision
      && a.observation.source.value == b.observation.source.value
      && a.observation.acquisition_epoch == b.observation.acquisition_epoch
      && a.service.value == b.service.value && a.service.source.value == b.service.source.value
      && a.ait_incarnation == b.ait_incarnation
  }
  func isCurrent(_ receipt: MMTApplicationResourceReceipt) -> Bool {
    guard receipt.presentationEpoch == current.presentationEpoch, let projection else {
      return false
    }
    var native = receipt.native
    return kirino_mmt_application_projection_is_resource_current(projection.handle, &native)
  }
  func resource(path: String, scope: MMTApplicationResourceScope) throws -> MMTApplicationResource?
  {
    guard scope.presentationEpoch == current.presentationEpoch, let projection else {
      throw MMTApplicationDataError.stale
    }
    var native = scope.native
    var result = KirinoMMTApplicationResourceResult()
    let bytes = Array(path.utf8)
    let status = bytes.withUnsafeBufferPointer {
      kirino_mmt_application_projection_resource(
        projection.handle, &native, $0.baseAddress, $0.count, &result)
    }
    guard status == KIRINO_OK else {
      throw status == KIRINO_INVALID_DATA ? .invalidPath : MMTApplicationDataError(status)
    }
    switch result.status {
    case KIRINO_MMT_APPLICATION_RESOURCE_PENDING: return nil
    case KIRINO_MMT_APPLICATION_RESOURCE_ABSENT: throw MMTApplicationDataError.absent
    case KIRINO_MMT_APPLICATION_RESOURCE_STALE: throw MMTApplicationDataError.stale
    case KIRINO_MMT_APPLICATION_RESOURCE_LIMITED: throw MMTApplicationDataError.limited
    case KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE:
      guard let h = result.resource else { throw MMTApplicationDataError.stale }
      return try .init(adopting: h, presentationEpoch: current.presentationEpoch)
    default: throw MMTApplicationDataError.stale
    }
  }
  func directoryContents(prefix: String, scope: MMTApplicationResourceScope) throws
    -> MMTApplicationDirectoryContents
  {
    guard scope.presentationEpoch == current.presentationEpoch, let projection else {
      throw MMTApplicationDataError.stale
    }
    var native = scope.native
    var result = KirinoMMTApplicationDirectoryResult()
    let bytes = Array(prefix.utf8)
    try checkDirectoryCall(
      bytes.withUnsafeBufferPointer {
        kirino_mmt_application_projection_directory(
          projection.handle, &native, $0.baseAddress, $0.count, &result)
      })
    return try .init(adopting: result, presentationEpoch: current.presentationEpoch)
  }
  func cacheDirectory(prefix: String, scope: MMTApplicationResourceScope) throws
    -> MMTApplicationDirectoryCache?
  {
    guard scope.presentationEpoch == current.presentationEpoch, let projection else {
      throw MMTApplicationDataError.stale
    }
    var native = scope.native
    var result = KirinoMMTApplicationDirectoryCacheResult()
    let bytes = Array(prefix.utf8)
    try checkDirectoryCall(
      bytes.withUnsafeBufferPointer {
        kirino_mmt_application_projection_cache_directory(
          projection.handle, &native, $0.baseAddress, $0.count, &result)
      })
    return try adoptDirectoryCache(result, epoch: current.presentationEpoch)
  }
  func isCurrent(_ receipt: MMTApplicationDirectoryCacheReceipt) -> Bool {
    guard receipt.presentationEpoch == current.presentationEpoch, let projection else {
      return false
    }
    return kirino_mmt_application_projection_is_directory_current(projection.handle, receipt.native)
  }
  func publishUnavailable(
    epoch: UInt64, state: ProgramProjectionState = .unknown, reason: ProgramProjectionReason
  ) {
    let unavailable = MMTApplicationPresentationState.unavailable(
      epoch: epoch, state: state, reason: reason)
    projection = nil
    if signature(unavailable) != stateSignature {
      if reason == .evicted || reason == .limit {
        reset(.historyLost, baseline: unavailable)
      } else {
        current = unavailable
        stateSignature = signature(unavailable)
        emit(.baseline(unavailable))
      }
    }
  }
  private func poll(final: Bool = false) async {
    guard !closed, let reception, let clock else { return }
    if reception.hasEnded {
      lifetime?.cancel(reception.failure)
      close(reception.failure)
      return
    }
    guard reception.isAttached else { return }
    let snapshot: MMTApplicationPresentationSnapshot
    do { snapshot = try .init(reception) } catch {
      publishUnavailable(
        epoch: current.presentationEpoch,
        reason: (error as? MMTApplicationDataError) == .limited ? .limit : .noEvidence)
      return
    }
    let position = await clock(final)
    guard !closed, self.reception === reception, lifetime?.canRead != false else { return }
    guard let position else {
      publishUnavailable(epoch: current.presentationEpoch, reason: .noEvidence)
      return
    }
    guard lifetime?.matches(position.identity.scope.epoch) != false else { return }
    guard position.identity.scope.epoch == current.presentationEpoch else { return }
    guard let p = MMTApplicationNativeProjection(snapshot, clock: position) else {
      publishUnavailable(epoch: position.identity.scope.epoch, reason: .noEvidence)
      return
    }
    let view = p.view
    guard view.state == KIRINO_PROJECTION_KNOWN else {
      publishUnavailable(
        epoch: view.presentation_epoch,
        state: ProgramProjectionState(rawValue: view.state.rawValue) ?? .unknown,
        reason: ProgramProjectionReason(rawValue: view.reason.rawValue) ?? .noEvidence)
      return
    }
    var apps: [UInt64: [MMTApplication]] = [:]
    var directories: [UInt64: [MMTApplicationDirectory]] = [:]
    var devices: [UInt64: [MMTApplicationLayoutDevice]] = [:]
    func state(_ value: KirinoMMTApplicationStateView, projected: Bool = false)
      -> MMTApplicationPresentationState
    {
      let ait = value.receipt.ait_incarnation
      if apps[ait] == nil {
        apps[ait] = nativeValues(value.applications, value.application_count).map {
          MMTApplication($0, recording: recording)
        }
      }
      let directory = value.directories?.pointee.scope.directory_incarnation ?? 0
      if directories[directory] == nil {
        directories[directory] = nativeValues(value.directories, value.directory_count).map {
          MMTApplicationDirectory($0, presentationEpoch: view.presentation_epoch)
        }
      }
      let layout = value.layout?.pointee.incarnation ?? 0
      if let l = value.layout?.pointee, devices[layout] == nil {
        devices[layout] = nativeValues(l.devices, l.device_count).map(
          MMTApplicationLayoutDevice.init)
      }
      return .init(
        native: value, observation: view.observation, presentationEpoch: view.presentation_epoch,
        recording: recording, applications: apps[ait], directories: directories[directory],
        layoutDevices: devices[layout], projection: projected ? view : nil)
    }
    var frame = MMTApplicationPresentationFrame(
      epoch: view.presentation_epoch,
      receiverSequence: view.receiver_sequence, utcLowerMicroseconds: view.utc_lower.value,
      paused: final ? false : position.paused, latestState: state(view.application, projected: true)
    )
    frame.evictedThrough = view.evicted_through
    frame.projection = p
    frame.projectedSequence = view.state_sequence
    for projected in nativeValues(view.changes, view.change_count) {
      let change = projected.change
      frame.projectedSequence = max(frame.projectedSequence, change.sequence)
      let activation = projected.activation_utc_upper.value
      switch change.kind {
      case KIRINO_MMT_APPLICATION_ROUTE, KIRINO_MMT_APPLICATION_AIT,
        KIRINO_MMT_APPLICATION_DIRECTORY, KIRINO_MMT_APPLICATION_LAYOUT:
        guard change.sequence > stateFloor else { continue }
        let kind: MMTApplicationPresentationChange.Kind =
          change.kind == KIRINO_MMT_APPLICATION_ROUTE
          ? .route
          : change.kind == KIRINO_MMT_APPLICATION_AIT
            ? .ait : change.kind == KIRINO_MMT_APPLICATION_DIRECTORY ? .directory : .layout
        frame.states.append(
          .init(
            sequence: change.sequence, activationMicroseconds: activation, kind: kind,
            state: state(change.state)))
      case KIRINO_MMT_APPLICATION_EVENT:
        guard let event = change.event?.pointee,
          event.receipt.incarnation > eventFloor(for: event.receipt.tag),
          selection.generalTags.contains(event.receipt.tag),
          !fired.contains(event.receipt.incarnation)
        else { continue }
        var timing = KirinoMMTApplicationEventTimingView()
        var receipt = event.receipt
        let status = kirino_mmt_application_event_timing(
          p.handle, &receipt, selection.nptReferenceTag != nil,
          selection.nptReferenceTag ?? 0, &timing)
        guard status == KIRINO_OK else { continue }
        let payload =
          pending[event.receipt.incarnation]?.payload ?? MMTApplicationEventPayload(event)
        frame.events.append(
          .init(
            payload: payload, activationMicroseconds: activation,
            targetMicroseconds: timing.state == KIRINO_PROJECTION_KNOWN
              ? timing.target_utc_upper.value : nil,
            unsupported: timing.support_status == KIRINO_UNSUPPORTED
              ? (event.time_mode == 2 ? .nptReference : .timeMode(event.time_mode)) : nil))
      case KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION:
        if change.sequence > signalFloor, let v = change.viewer?.pointee {
          frame.viewers.append(
            .init(
              sequence: change.sequence, activationMicroseconds: activation,
              value: .init(
                signal: .init(native: v.receipt, presentationEpoch: view.presentation_epoch),
                dataEventID: v.data_event_id, groupID: v.group_id)))
        }
      case KIRINO_MMT_APPLICATION_NPT_REFERENCE:
        if change.sequence > signalFloor, let v = change.npt_reference?.pointee,
          v.support_status == KIRINO_UNSUPPORTED
        {
          frame.unsupported.append(
            .init(
              sequence: change.sequence, activationMicroseconds: activation,
              value: .init(
                signal: .init(native: v.receipt, presentationEpoch: view.presentation_epoch),
                reason: .nptScale(v.scale), rawTime: v.npt)))
        }
      default: break
      }
    }
    let updatedEvents = Set(frame.events.map(\.sequence))
    // The Swift queue owns accepted payloads even after journal eviction.
    // Recompute NPT from the reference valid at every presented point.
    for event in pending.values
    where event.payload.timeMode == 2 && !updatedEvents.contains(event.sequence) {
      var timing = KirinoMMTApplicationEventTimingView()
      if let tag = selection.nptReferenceTag {
        _ = kirino_mmt_application_npt_time(p.handle, tag, event.payload.timeValue, &timing)
      }
      frame.events.append(
        .init(
          payload: event.payload, activationMicroseconds: event.activationMicroseconds,
          targetMicroseconds: timing.state == KIRINO_PROJECTION_KNOWN
            ? timing.target_utc_upper.value : nil,
          unsupported: timing.support_status == KIRINO_UNSUPPORTED ? .nptReference : nil))
    }
    frame.resourceRevision = kirino_mmt_application_projection_resource_revision(p.handle)
    accept(frame)
  }
}
