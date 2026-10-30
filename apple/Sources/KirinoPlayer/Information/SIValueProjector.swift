// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

private struct InventoryProjection {
  let id: PlaybackServiceID?
  let transport: ServiceTransport
  let components: [ServiceComponentInformation]
  let name: BroadcastText
}
enum SIValueProjector {
  static func services(
    _ si: OpaquePointer, sharing old: ServiceInformationSnapshot? = nil,
    onRelease: (@Sendable () -> Void)? = nil
  )
    -> ServiceInformationSnapshot
  {
    guard let v = kirino_si_snapshot_view(si)?.pointee else { return .init() }
    let stamp = InformationStamp(
      v.acquisition, contentRevision: v.acquisition.typed_content_revision)
    var plan = InformationCopyPlan()
    let shared =
      old?.stamp.observation == stamp.observation
      && old?.stamp.contentRevision == stamp.contentRevision && old?.state != .limited
      && old?.programState != .limited
    if !shared {
      plan.content(BroadcastServiceContent.self, count: v.service_details_count + v.service_count)
      plan.array(v.service_details, v.service_details_count)
      for s in buffer(v.service_details, v.service_details_count) {
        plan.subject(s.subject)
        plan.source(s.source)
        plan.text(s.provider)
        plan.text(s.name)
      }
      plan.array(v.services, v.service_count)
      plan.content(InventoryProjection.self, count: v.service_count)
      for service in buffer(v.services, v.service_count) {
        plan.text(service.name)
        plan.transport(service.transport)
        plan.array(service.components, service.component_count)
        for component in buffer(service.components, service.component_count) {
          plan.array(component.languages, component.language_count)
          plan.transport(component.transport)
        }
        plan.content(ServiceComponentContent.self, count: service.component_count)
      }
      for e in buffer(v.events, v.event_count) { plan.event(e) }
    }
    plan.array(v.programs, v.program_count)
    for program in buffer(v.programs, v.program_count) {
      plan.subject(program.subject)
      plan.source(program.source)
    }
    guard let storage = InformationStorage(si: si, bytes: plan.bytes, onRelease: onRelease) else {
      return .init(
        stamp: stamp, state: .limited, programState: .limited,
        minimumCopyBytes: plan.bytes + 128)
    }
    var services: [BroadcastService]
    let programs: [BroadcastProgram]
    if shared, let old {
      services = old.services
      programs = old.programs
    } else {
      let inventory = buffer(v.services, v.service_count).map { common in
        InventoryProjection(
          id: common.id.value == 0 ? nil : PlaybackServiceID(common.id),
          transport: ServiceTransport(common.transport, storage: storage),
          components: buffer(common.components, common.component_count).map {
            ServiceComponentInformation($0, storage)
          }, name: BroadcastText(common.name, storage))
      }
      services = buffer(v.service_details, v.service_details_count).map { detail in
        let association = BroadcastServiceAssociation(detail.association)
        let common = association.serviceID.flatMap { id in inventory.first { $0.id == id } }
        return BroadcastService(
          id: association.serviceID,
          transport: common?.transport,
          subject: BroadcastSubject(detail.subject, storage: storage),
          source: BroadcastSignallingSource(detail.source, storage: storage),
          association: association,
          components: common?.components ?? [], actual: detail.subject.actual,
          serviceType: detail.has_service_type ? detail.service_type : nil,
          provider: BroadcastText(detail.provider, storage),
          name: BroadcastText(detail.name, storage),
          eitSchedule: detail.eit_schedule, eitPresentFollowing: detail.eit_present_following,
          freeCAMode: detail.free_ca_mode, runningStatus: detail.running_status,
          tableID: detail.source.table_id, version: detail.version,
          observedOffset: detail.observed_offset)
      }
      for common in inventory
      where common.id == nil || !services.contains(where: { $0.id == common.id }) {
        services.append(
          BroadcastService(
            id: common.id, transport: common.transport,
            subject: nil, source: nil,
            association: common.id.map { .bound($0) } ?? .unresolved,
            components: common.components, actual: true, serviceType: nil,
            provider: BroadcastText(.init(), storage), name: common.name,
            eitSchedule: nil, eitPresentFollowing: nil, freeCAMode: nil,
            runningStatus: nil, tableID: nil, version: nil, observedOffset: nil))
      }
      programs = buffer(v.events, v.event_count).map { BroadcastProgram($0, storage) }
    }
    let acquisitions = buffer(v.programs, v.program_count).map {
      BroadcastProgramAcquisition(
        subject: BroadcastSubject($0.subject, storage: storage),
        source: BroadcastSignallingSource($0.source, storage: storage),
        association: BroadcastServiceAssociation($0.association),
        actual: $0.subject.actual, following: $0.following, hasPublication: $0.has_publication,
        state: InformationState($0.acquisition), version: $0.version,
        reasons: $0.acquisition.reasons,
        observedOffset: $0.observed_offset, eventCount: $0.event_count)
    }
    return .init(
      stamp: stamp, state: InformationState(v.acquisition.services),
      programState: InformationState(v.acquisition.events), services: services,
      programs: programs, acquisitions: acquisitions, storage: storage,
      publishedServices: .init(
        state: .init(v.published_services), reasons: v.published_services.reasons),
      publishedPrograms: .init(
        state: .init(v.published_events), reasons: v.published_events.reasons))
  }
  static func projection(
    _ value: KirinoProgramProjectionView, si: OpaquePointer, identity: PresentationIdentity,
    stamp: InformationStamp, onRelease: (@Sendable () -> Void)? = nil
  ) -> (PresentedProgramInformation, Int) {
    var plan = InformationCopyPlan()
    plan.clock(value.lower_utc_witness)
    plan.clock(value.upper_utc_witness)
    plan.source(value.program_source)
    plan.subject(value.program_subject)
    if let e = value.present { plan.event(e.pointee) }
    if let e = value.following { plan.event(e.pointee) }
    guard let storage = InformationStorage(si: si, bytes: plan.bytes, onRelease: onRelease) else {
      return (
        .unknown(
          identity, stamp: stamp, reason: .limit),
        plan.bytes + 128
      )
    }
    return (
      PresentedProgramInformation(
        stamp: stamp, identity: identity,
        programAcquisition: InformationState(value.acquisition),
        programAcquisitionReasons: value.acquisition.reasons,
        state: ProgramProjectionState(rawValue: value.state.rawValue) ?? .unknown,
        reason: ProgramProjectionReason(rawValue: value.reason.rawValue) ?? .noEvidence,
        presented: PlaybackTime(value.presented),
        utcLower: PlaybackTime(value.utc_lower),
        utcUpper: PlaybackTime(value.utc_upper),
        utcUncertainty: PlaybackTime(value.utc_uncertainty),
        validBegin: PlaybackTime(value.valid_begin),
        validEnd: PlaybackTime(value.valid_end),
        lowerUTCWitness: BroadcastClockWitness(value.lower_utc_witness, storage: storage),
        upperUTCWitness: BroadcastClockWitness(value.upper_utc_witness, storage: storage),
        programObservedOffset: value.program_observed_offset,
        sourceOriginProven: value.source_origin_proven,
        programSource: BroadcastSignallingSource(value.program_source, storage: storage),
        programSubject: BroadcastSubject(value.program_subject, storage: storage),
        present: value.present.map { BroadcastProgram($0.pointee, storage) },
        following: value.following.map { BroadcastProgram($0.pointee, storage) }), 0
    )
  }
}
