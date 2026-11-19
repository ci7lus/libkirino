// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

actor MMTApplicationPresentationCoordinator {
  private let limits: MMTApplicationPresentationLimits
  private let reception: MMTApplicationReception?
  private let lifetime: MMTApplicationPresentationLifetime?
  private let recording: Bool
  private let clock: (@Sendable () async -> MMTApplicationPresentationClock?)?
  private var task: Task<Void, Never>?
  private var closed = false
  private var mailboxes: [UUID: MMTApplicationPresentationMailbox] = [:]
  private var current = MMTApplicationPresentationState.pending(epoch: 1)
  private var projection: MMTApplicationNativeProjection?
  private var selection = MMTApplicationEventSelection()
  private var receiverSequence: UInt64 = 0, selectionFloor: UInt64 = 0, stateFloor: UInt64 = 0,
    signalFloor: UInt64 = 0
  private var pending: [UInt64: MMTApplicationPresentationEventCandidate] = [:]
  private var fired: Set<UInt64> = []
  private var stateSignature = ""
  private var acquisition: AcquisitionIdentity?
  init(
    limits: MMTApplicationPresentationLimits = .init(), reception: MMTApplicationReception? = nil,
    lifetime: MMTApplicationPresentationLifetime? = nil, recording: Bool = false,
    clock: (@Sendable () async -> MMTApplicationPresentationClock?)? = nil
  ) {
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
    let mailbox = MMTApplicationPresentationMailbox(capacity: limits.maxDeliveries)
    mailbox.enqueue(.baseline(current), baseline: current)
    if closed { mailbox.close(drain: true) } else { mailboxes[id] = mailbox }
    return .init(mailbox) { [weak self] in Task { await self?.unsubscribe(id) } }
  }
  private func unsubscribe(_ id: UUID) { mailboxes.removeValue(forKey: id)?.close() }
  func close(_ error: MMTApplicationDataError? = nil, drain: Bool = false) {
    closed = true
    task?.cancel()
    task = nil
    pending.removeAll()
    fired.removeAll()
    for mailbox in mailboxes.values { mailbox.close(error, drain: drain) }
    mailboxes.removeAll()
    if !drain { projection = nil }
  }
  func setEventSelection(_ value: MMTApplicationEventSelection) throws {
    guard value.generalTags.count <= 3 else { throw MMTApplicationDataError.invalidSelection }
    guard !closed else { throw MMTApplicationDataError.cancelled }
    selection = value
    pending.removeAll()
    fired.removeAll()
    selectionFloor = receiverSequence
    if let reception {
      var page: OpaquePointer?
      if kirino_mmt_application_data_read(reception.handle, nil, &page) == KIRINO_OK, let page {
        if let view = kirino_mmt_application_page_view(page) {
          selectionFloor = view.pointee.next.sequence
        }
        kirino_mmt_application_page_release(page)
      }
    }
  }
  private func emit(_ delivery: MMTApplicationPresentationDelivery) {
    for mailbox in mailboxes.values { mailbox.enqueue(delivery, baseline: current) }
  }
  private func reset(
    _ reason: MMTApplicationPresentationGap, baseline: MMTApplicationPresentationState
  ) {
    current = baseline
    stateSignature = signature(baseline)
    pending.removeAll()
    fired.removeAll()
    for mailbox in mailboxes.values { mailbox.reset(reason, baseline: current) }
  }
  private func signature(_ state: MMTApplicationPresentationState) -> String {
    let l = state.layout
    let dirs = state.directories.map {
      "\($0.scope.native.dt_incarnation):\($0.scope.native.directory_incarnation):\($0.scope.native.directory_index)"
    }.joined(separator: ",")
    return
      "\(state.status):\(state.presentationEpoch):\(String(describing: state.observation)):\(String(describing: state.service)):\(String(describing: state.route)):\(state.ait?.receipt.incarnation ?? 0):\(dirs):\(l?.incarnation ?? 0):\(String(describing: l?.presentationState)):\(String(describing: l?.selectedLayoutNumber)):\(String(describing: l?.selectedDeviceID)):\(String(describing: l?.selectedRegionNumber)):\(String(describing: state.resourceError))"
  }
  private enum Action {
    case state(MMTApplicationPresentationStateCandidate)
    case event(MMTApplicationPresentationEventCandidate)
    var key: (Int64, Int, UInt64) {
      switch self {
      case .state(let v): (v.activationMicroseconds, 0, v.sequence)
      case .event(let v):
        (
          max(v.activationMicroseconds, v.targetMicroseconds ?? v.activationMicroseconds), 1,
          v.sequence
        )
      }
    }
  }
  func accept(_ frame: MMTApplicationPresentationFrame) {
    guard !closed else { return }
    if frame.epoch != current.presentationEpoch {
      projection = nil
      stateFloor = 0
      signalFloor = 0
      selectionFloor = 0
      acquisition = nil
      reset(.presentationChanged, baseline: .pending(epoch: frame.epoch))
    }
    if let observation = frame.latestState?.observation {
      if let acquisition, acquisition != observation {
        projection = nil
        stateFloor = 0
        signalFloor = 0
        reset(.acquisitionChanged, baseline: .pending(epoch: frame.epoch))
      }
      acquisition = observation
    }
    if frame.evictedThrough > receiverSequence, receiverSequence != 0 {
      stateFloor = frame.evictedThrough
      signalFloor = frame.evictedThrough
      selectionFloor = frame.receiverSequence
      reset(.historyLost, baseline: frame.latestState ?? .pending(epoch: frame.epoch))
    }
    receiverSequence = max(receiverSequence, frame.receiverSequence)
    if let p = frame.projection { projection = p }
    for event in frame.events
    where event.sequence > selectionFloor
      && selection.generalTags.contains(event.payload.receipt.tag)
      && !fired.contains(event.sequence)
    {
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
    }
    actions.sort { $0.key < $1.key }
    for action in actions {
      switch action {
      case .state(let v):
        stateFloor = max(stateFloor, v.sequence)
        let next = signature(v.state)
        if next != stateSignature {
          current = v.state
          stateSignature = next
          emit(.changes([.init(kind: v.kind, sequence: v.sequence, state: current)]))
        }
      case .event(let v):
        if let reason = v.unsupported {
          emit(
            .unsupported(
              .init(
                signal: .init(native: v.payload.receipt), reason: reason,
                rawTime: v.payload.timeValue)))
        } else if let ait = current.ait {
          emit(.event(.init(v.payload, application: ait.receipt)))
        } else {
          continue
        }
        pending.removeValue(forKey: v.sequence)
        fired.insert(v.sequence)
      }
    }
    if let latest = frame.latestState, signature(latest) != stateSignature {
      current = latest
      stateSignature = signature(latest)
      emit(.changes([.init(kind: .layout, sequence: stateFloor, state: current)]))
    }
    for (sequence, viewer) in frame.viewers where sequence > signalFloor {
      emit(.viewerParticipation(viewer))
    }
    for (sequence, unsupported) in frame.unsupported where sequence > signalFloor {
      emit(.unsupported(unsupported))
    }
    signalFloor = max(
      signalFloor, frame.viewers.map(\.0).max() ?? 0, frame.unsupported.map(\.0).max() ?? 0)
    // Only retained journal entries can be encountered again.
    fired = fired.filter { $0 > frame.evictedThrough }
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
  private func poll() async {
    guard !closed, let reception, let clock else { return }
    if reception.hasEnded {
      close(reception.failure)
      return
    }
    guard reception.isAttached, let snapshot = try? MMTApplicationPresentationSnapshot(reception),
      let clock = await clock(), !closed, lifetime?.canRead != false,
      let p = MMTApplicationNativeProjection(snapshot, clock: clock)
    else { return }
    let view = p.view
    guard view.state == KIRINO_PROJECTION_KNOWN else { return }
    var frame = MMTApplicationPresentationFrame(
      epoch: view.presentation_epoch,
      receiverSequence: view.receiver_sequence, utcLowerMicroseconds: view.utc_lower.value,
      paused: clock.paused,
      latestState: .init(
        native: view.application, observation: view.observation,
        presentationEpoch: view.presentation_epoch, recording: recording, projection: view))
    frame.evictedThrough = view.evicted_through
    frame.projection = p
    for projected in nativeValues(view.changes, view.change_count) {
      let change = projected.change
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
            state: .init(
              native: change.state, observation: view.observation,
              presentationEpoch: view.presentation_epoch, recording: recording)))
      case KIRINO_MMT_APPLICATION_EVENT:
        guard let event = change.event?.pointee, event.receipt.incarnation > selectionFloor,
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
              ? .timeMode(event.time_mode) : nil))
      case KIRINO_MMT_APPLICATION_VIEWER_PARTICIPATION:
        if change.sequence > signalFloor, let v = change.viewer?.pointee {
          frame.viewers.append(
            (
              change.sequence,
              .init(
                signal: .init(native: v.receipt), dataEventID: v.data_event_id, groupID: v.group_id)
            ))
        }
      case KIRINO_MMT_APPLICATION_NPT_REFERENCE:
        if change.sequence > signalFloor, let v = change.npt_reference?.pointee,
          v.support_status == KIRINO_UNSUPPORTED
        {
          frame.unsupported.append(
            (
              change.sequence,
              .init(signal: .init(native: v.receipt), reason: .nptScale(v.scale), rawTime: v.npt)
            ))
        }
      default: break
      }
    }
    accept(frame)
  }
}
