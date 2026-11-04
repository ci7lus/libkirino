// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

private func eventTime(_ value: KirinoBroadcastEventTimeView) -> BroadcastEventTime {
  let raw = value.raw_value
  switch value.kind {
  case KIRINO_BROADCAST_TIME_IMMEDIATE: return .immediate
  case KIRINO_BROADCAST_TIME_NPT:
    return .npt(raw)
  case KIRINO_BROADCAST_TIME_UTC_JST_MJD:
    func bcd(_ n: UInt64) -> Int64 { Int64((n >> 4 & 15) * 10 + (n & 15)) }
    let seconds =
      (Int64(raw >> 24) - 40587) * 86400 + bcd(raw >> 16) * 3600 + bcd(raw >> 8) * 60
      + bcd(raw) - 9 * 3600
    let time = PlaybackTime(value: seconds, timescale: 1)
    return value.raw_mode == 1 ? .recordingUTC(time) : .broadcastUTC(time)
  case KIRINO_BROADCAST_TIME_RELATIVE: return .relative(raw: raw)
  default: return .unknown(mode: value.raw_mode, raw: raw)
  }
}
private func convertEvent(_ value: KirinoBroadcastEventView, storage: InformationStorage)
  -> ObservedBroadcastEvent
{
  let npt: BroadcastNPTReference? =
    value.kind == KIRINO_BROADCAST_EVENT_NPT_REFERENCE
    ? .init(
      contentID: value.npt.content_id, postDiscontinuity: value.npt.post_discontinuity,
      stcReference90kHz: value.npt.stc_reference_90khz, nptReference: value.npt.npt_reference,
      scaleNumerator: value.npt.scale_numerator,
      scaleDenominator: value.npt.scale_denominator,
      completionSourceOffset: value.has_completion_source_offset
        ? value.completion_source_offset : nil,
      storage: storage
    ) : nil
  return ObservedBroadcastEvent(
    observation: AcquisitionIdentity(value.stamp.observation),
    service: PlaybackServiceID(value.service),
    componentTag: value.component_tag, pid: value.pid, groupID: value.group_id,
    dataEventID: value.data_event_id,
    version: value.version, descriptorOrdinal: value.descriptor_ordinal,
    sequence: value.sequence,
    sourceOffset: value.source_offset, completionSourceOffset: value.completion_source_offset,
    time: eventTime(value.time), messageType: value.message_type, messageID: value.message_id,
    privateBytes: informationData(
      pointer: value.private_bytes, count: value.private_size, storage: storage), npt: npt,
    storage: storage)
}
func validateBroadcastSections(_ values: UnsafeBufferPointer<KirinoBroadcastEventView>) throws {
  var index = 0
  while index < values.count {
    let first = values[index]
    guard first.has_source_offset, first.has_completion_source_offset,
      first.sequence == first.section_first_sequence,
      first.section_last_sequence >= first.sequence,
      first.section_last_sequence - first.sequence < UInt64(values.count - index)
    else { throw BroadcastAccessError.stale }
    let count = Int(first.section_last_sequence - first.sequence + 1)
    for j in 0..<count {
      let value = values[index + j]
      guard value.sequence == first.sequence + UInt64(j),
        value.section_first_sequence == first.section_first_sequence,
        value.section_last_sequence == first.section_last_sequence,
        value.source_offset == first.source_offset,
        value.pid == first.pid, value.service.value == first.service.value,
        value.stamp.observation.source.value == first.stamp.observation.source.value,
        value.stamp.observation.acquisition_epoch
          == first.stamp.observation.acquisition_epoch,
        value.component_tag == first.component_tag,
        j == 0 || value.descriptor_ordinal > values[index + j - 1].descriptor_ordinal
      else { throw BroadcastAccessError.stale }
    }
    index += count
  }
}
actor BroadcastEventCoordinator {
  private struct Entry {
    let mailbox: BroadcastEventMailbox
    var cursor: BroadcastCursor
    var timeline: BroadcastEventTimeline
    var baseline: BroadcastPresentationBaseline
    let token: UInt64
  }
  private var entries: [UUID: Entry] = [:]
  private var sequence: UInt64 = 0
  private var task: Task<Void, Never>?
  private var clock: (@Sendable () async -> BroadcastPresentationClock?)?
  private var control: BroadcastControl?
  func subscribe(
    _ control: BroadcastControl, epoch: UInt64,
    clock: @escaping @Sendable () async -> BroadcastPresentationClock?
  ) throws -> BroadcastEventSubscription {
    guard entries.count < 8 else { throw BroadcastAccessError.limited }
    let (_, token) = try control.current()
    guard sequence < UInt64.max else { throw BroadcastAccessError.limited }
    sequence += 1
    let baseline = try baseline(control, presentationEpoch: epoch, subscriptionEpoch: sequence)
    let mailbox = BroadcastEventMailbox()
    try control.registerEvents(mailbox, token: token)
    var timeline = BroadcastEventTimeline(
      observation: baseline.stamp.observation, presentationEpoch: epoch,
      subscriptionEpoch: sequence)
    timeline.baseline(baseline.nptReferences)
    let id = UUID()
    entries[id] = Entry(
      mailbox: mailbox, cursor: baseline.cursor, timeline: timeline, baseline: baseline,
      token: token)
    self.clock = clock
    self.control = control
    if task == nil {
      task = Task { [weak self] in
        while !Task.isCancelled {
          guard let interval = await self?.tick() else { break }
          try? await Task.sleep(for: interval)
        }
      }
    }
    return BroadcastEventSubscription(
      mailbox: mailbox,
      resync: { [weak self] in
        guard let self else { throw BroadcastAccessError.cancelled }
        return try await self.resynchronize(id)
      }, finish: { [weak self] in await self?.cancel(id) })
  }
  private func baseline(
    _ control: BroadcastControl, presentationEpoch: UInt64, subscriptionEpoch: UInt64
  ) throws -> BroadcastPresentationBaseline {
    let (collector, token) = try control.current()
    var raw: OpaquePointer?
    try broadcastStatus(kirino_broadcast_resynchronize(collector.handle, &raw))
    guard let raw else { throw BroadcastAccessError.limited }
    defer { kirino_broadcast_baseline_release(raw) }
    let view = kirino_broadcast_baseline_view(raw)!.pointee
    guard view.state == KIRINO_BROADCAST_ACCESS_AVAILABLE else {
      throw view.state == KIRINO_BROADCAST_ACCESS_DISABLED
        ? BroadcastAccessError.disabled : .pending
    }
    var lease: OpaquePointer?
    try broadcastStatus(
      kirino_broadcast_baseline_reserve_copied_bytes(
        raw, 512 + view.npt_reference_count * 1024, &lease))
    guard let lease else { throw BroadcastAccessError.limited }
    let storage = InformationStorage(adopting: lease)
    let references = buffer(view.npt_references, view.npt_reference_count).map {
      convertEvent($0, storage: storage)
    }
    try control.validate(token)
    return .init(
      stamp: BroadcastStamp(view.stamp), presentationEpoch: presentationEpoch,
      subscriptionEpoch: subscriptionEpoch,
      cursor: BroadcastCursor(native: view.cursor), state: BroadcastModuleState(view.state),
      nptReferences: references,
      catalog: try BroadcastCatalog(NativeBroadcastCatalog(baseline: raw)))
  }
  private func resynchronize(_ id: UUID) async throws -> BroadcastPresentationBaseline {
    guard var entry = entries[id], !entry.mailbox.isCancelled, let control, let clock else {
      throw BroadcastAccessError.cancelled
    }
    let evidence = await clock()
    guard entries[id] != nil else { throw BroadcastAccessError.cancelled }
    let (_, currentToken) = try control.current()
    guard evidence != nil || currentToken == entry.token else {
      throw BroadcastAccessError.pending
    }
    let epoch = evidence?.presentationEpoch ?? entry.baseline.presentationEpoch
    guard sequence < UInt64.max else { throw BroadcastAccessError.limited }
    sequence += 1
    let value = try baseline(control, presentationEpoch: epoch, subscriptionEpoch: sequence)
    let (_, token) = try control.current()
    entry = Entry(
      mailbox: entry.mailbox, cursor: value.cursor,
      timeline: BroadcastEventTimeline(
        observation: value.stamp.observation, presentationEpoch: epoch,
        subscriptionEpoch: sequence), baseline: value, token: token)
    entry.timeline.baseline(value.nptReferences)
    if let evidence { entry.timeline.establishCut(evidence) }
    try control.withCurrent(token) { try entry.mailbox.resynchronize() }
    entries[id] = entry
    return value
  }
  private func cancel(_ id: UUID) {
    entries.removeValue(forKey: id)?.mailbox.cancel()
    if entries.isEmpty {
      task?.cancel()
      task = nil
    }
  }
  func invalidate() {
    for entry in entries.values {
      entry.mailbox.enqueue(.gap(Self.gap(UInt32(KIRINO_BROADCAST_GAP_SOURCE_CHANGED))))
    }
  }
  private static func gap(_ reasons: UInt32) -> BroadcastGap {
    var value = KirinoBroadcastGap()
    value.reasons = reasons
    return BroadcastGap(value)
  }
  /// Returns the delay before the next tick, or nil when the loop ends. Events wait
  /// for their presentation position, so only pending events need the short interval;
  /// newly observed events are still ahead of presentation after the idle interval.
  private func tick() async -> Duration? {
    guard !entries.isEmpty, let control, let clock else {
      task = nil
      return nil
    }
    let needsClock = entries.values.contains {
      !$0.mailbox.isCancelled && !$0.mailbox.requiresResynchronization
    }
    let evidence = needsClock ? await clock() : nil
    for id in Array(entries.keys) {
      guard var entry = entries[id] else { continue }
      if entry.mailbox.isCancelled {
        cancel(id)
        continue
      }
      guard !entry.mailbox.requiresResynchronization else {
        entry.timeline.baseline([])
        entries[id] = entry
        continue
      }
      do {
        let (collector, token) = try control.current()
        guard token == entry.token else { throw BroadcastAccessError.stale }
        if let evidence {
          guard evidence.presentationEpoch == entry.timeline.presentationEpoch,
            evidence.observation == entry.timeline.observation
          else { throw BroadcastAccessError.stale }
          entry.timeline.establishCut(evidence)
        }
        var cursor = entry.cursor.native
        var raw: OpaquePointer?
        try broadcastStatus(kirino_broadcast_events(collector.handle, &cursor, 2048, &raw))
        guard let raw else { throw BroadcastAccessError.limited }
        defer { kirino_broadcast_event_page_release(raw) }
        let view = kirino_broadcast_event_page_view(raw)!.pointee
        if view.gap.reasons != 0 {
          entry.mailbox.enqueue(.gap(BroadcastGap(view.gap)))
          continue
        }
        let values = buffer(view.events, view.event_count)
        try validateBroadcastSections(values)
        if !values.isEmpty {
          let queued = entry.mailbox.queuedUsage
          let count = entry.timeline.pending.count + queued.events + values.count
          let pendingBytes = entry.timeline.pending.reduce(0) {
            $0 + 384 + $1.privateBytes.count
          }
          guard count <= 256,
            values.reduce(queued.bytes + pendingBytes, { $0 + 384 + $1.private_size })
              <= 256 * 1024
          else { throw BroadcastAccessError.limited }
          let bytes = values.reduce(512) {
            $0 + 1024 + $1.private_size + informationCopyPrefix
          }
          var lease: OpaquePointer?
          try broadcastStatus(
            kirino_broadcast_event_page_reserve_copied_bytes(raw, bytes, &lease))
          guard let lease else { throw BroadcastAccessError.limited }
          let storage = InformationStorage(adopting: lease)
          try entry.timeline.append(values.map { convertEvent($0, storage: storage) })
        }
        entry.cursor = BroadcastCursor(native: view.next_cursor)
        if let evidence {
          let events = entry.timeline.advance(evidence)
          if !events.isEmpty {
            try control.withCurrent(token) { entry.mailbox.enqueue(.events(events)) }
          }
        }
        entries[id] = entry
      } catch {
        let reasons =
          error as? BroadcastAccessError == .limited
          ? UInt32(KIRINO_BROADCAST_GAP_OVERFLOW)
          : UInt32(KIRINO_BROADCAST_GAP_SOURCE_CHANGED)
        entry.mailbox.enqueue(.gap(Self.gap(reasons)))
      }
    }
    let waiting = entries.values.contains { !$0.timeline.pending.isEmpty }
    return waiting ? .milliseconds(10) : .milliseconds(100)
  }
}
