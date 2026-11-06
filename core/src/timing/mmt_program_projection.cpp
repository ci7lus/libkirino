// SPDX-License-Identifier: MPL-2.0
#include "mmt/association.hpp"
#include "mmt/context.hpp"
#include "mmt_clock_journal.hpp"

namespace kirino::timing {
namespace {
bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

bool range(const KirinoSIEventView &e, int64_t &begin, int64_t &end) {
  int64_t length = 0;
  return e.start_time.valid && e.duration.valid && e.duration.value > 0 &&
         time::rescale_to_microseconds(e.start_time.value, {1, uint32_t(e.start_time.timescale)},
                                       begin) &&
         time::rescale_to_microseconds(e.duration.value, {1, uint32_t(e.duration.timescale)},
                                       length) &&
         checked_add(begin, length, end);
}
} // namespace

KirinoStatus project_mmt_program(const KirinoSISnapshot *si, const KirinoClockSnapshot *clock,
                                 const KirinoClockPublication *compact, KirinoServiceID service,
                                 KirinoClockStamp stamp, KirinoProgramProjection **out) {
  return api::boundary([&] {
    const auto budget = clock ? clock->budget : compact->budget;
    auto allocation = reserve_clock(
        budget, {0, 0, sizeof(KirinoProgramProjection) + clock_allocation_overhead, 1});
    auto result = std::make_unique<KirinoProgramProjection>();
    result->reservation = std::move(allocation);
    auto &v = result->view;
    v.observation = clock ? clock->view.observation : compact->observation;
    v.service = service;
    v.presented = stamp.time;
    v.native_epoch = stamp.native_epoch;
    v.presentation_epoch = stamp.presentation_epoch;
    v.reason = KIRINO_PROJECTION_NO_EVIDENCE;
    auto finish = [&] {
      *out = result.release();
      return KIRINO_OK;
    };
    const auto h = clock ? clock->mmt_history : compact->mmt_history;
    if (!stamp.evidence || !h)
      return finish();
    const auto &e = *stamp.evidence;
    const auto media_native = clock ? clock->media_native_epoch : compact->media_native_epoch;
    if (media_native && media_native != e.native_epoch) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    const auto scope = clock ? clock->media_scope_evidence : compact->media_scope_evidence;
    if (scope && (!same(scope->point.media_observation, e.point.media_observation) ||
                  scope->native_epoch != e.native_epoch)) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    const auto root = e.origin ? e.origin : e.shared_from_this();
    if (e.point.kind != KIRINO_TRANSPORT_MMT || !e.point.has_media_binding ||
        !same(e.point.observation, v.observation) ||
        !same(si->view.acquisition.observation, v.observation) ||
        service.source.value != e.point.service.source.value ||
        service.value != e.point.service.value || stamp.native_epoch != e.native_epoch ||
        stamp.presentation_epoch != e.presentation_epoch || stamp.time.epoch != e.native_epoch ||
        !si->mmt_information) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    const auto &mapping = *std::get<std::shared_ptr<const MMTClockRoot>>(e.source);
    const auto &current = *si->mmt_information;
    if (mapping.route_generation != mmt::route_generation(&current, mapping.context) ||
        !current.inventory ||
        std::none_of(current.inventory->tracks.begin(), current.inventory->tracks.end(),
                     [&](const auto &track) {
                       return e.mmt_binding && mmt::TrackConfiguration::equivalent(
                                                   track->data, e.mmt_binding->configuration->data);
                     })) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    const auto retained = std::find(h->points.begin(), h->points.end(), root);
    if (retained == h->points.end()) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
      return finish();
    }
    int64_t requested = 0;
    if (!stamp.time.valid || stamp.time.timescale <= 0 ||
        !time::rescale_to_microseconds(stamp.time.value, {1, uint32_t(stamp.time.timescale)},
                                       requested) ||
        requested < e.begin_us || requested > e.end_us ||
        (e.end_us > e.begin_us && requested == e.end_us))
      return finish();
    v.source_origin_proven =
        clock ? clock->view.recording_origin.precision == KIRINO_RECORDING_PRECISION_BOUNDED
              : compact->source_origin_proven;
    result->evidence = e.shared_from_this();
    result->mmt_history = h;
    v.track = e.point.track;
    v.interval_id = e.point.interval_id;
    v.valid_begin = micros(e.begin_us);
    v.valid_end = micros(e.end_us);
    v.valid_begin.epoch = v.valid_end.epoch = e.native_epoch;
    const auto mapped = project_mmt_clock(e, *h, requested);
    v.state = mapped.state;
    v.reason = mapped.reason;
    v.utc_lower = mapped.utc_lower;
    v.utc_upper = mapped.utc_upper;
    if (mapped.state != KIRINO_PROJECTION_KNOWN)
      return finish();
    v.utc_uncertainty = micros(mapped.utc_upper.value - mapped.utc_lower.value);
    auto &w = v.lower_utc_witness;
    w.kind = KIRINO_TRANSPORT_MMT;
    w.interval_id = v.interval_id;
    w.observed_offset = e.point.physical_offset;
    w.value.mmt.source = e.point.value.mmt.pts;
    w.value.mmt.qualification = KIRINO_CLOCK_UTC_QUALIFIED;
    w.value.mmt.lower_utc = v.utc_lower;
    w.value.mmt.upper_utc = v.utc_upper;
    for (const auto &n : h->ntp)
      if (n.qualified && n.leap == e.point.value.mmt.leap_indicator) {
        w.value.mmt.ntp_observed_offset = n.offset;
        w.value.mmt.flow = mmt::network_flow(n.flow);
        w.value.mmt.precision_log2 = n.precision;
        w.value.mmt.has_era = true;
        w.value.mmt.era = n.era;
        w.value.mmt.leap_indicator = n.leap;
      }
    if (h->calendar) {
      w.value.mmt.has_calendar = true;
      w.value.mmt.calendar_observed_offset = h->calendar->offset;
    }
    v.upper_utc_witness = w;
    v.state = KIRINO_PROJECTION_UNKNOWN;
    v.reason = KIRINO_PROJECTION_NO_PROGRAM;
    if (h->limited) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
      return finish();
    }
    std::shared_ptr<const MMTPFPublication> selected;
    for (const auto &p : h->programs) {
      if (p->gap_serial != h->gap_serial || !p->before || !p->after ||
          p->before->flow != p->after->flow || p->after->utc < p->before->utc ||
          p->route_generation != mmt::route_generation(&current, p->subject.source.context))
        continue;
      int64_t activation_upper = 0;
      if (!checked_add(p->after->utc, p->after->uncertainty_us, activation_upper) ||
          !checked_add(activation_upper, 1, activation_upper) ||
          activation_upper > v.utc_lower.value)
        continue;
      if (p->association == KIRINO_SI_ASSOCIATION_AMBIGUOUS) {
        if (mmt::association_candidate(current, p->subject.source, p->subject.service_id,
                                       service)) {
          v.state = KIRINO_PROJECTION_AMBIGUOUS;
          v.reason = KIRINO_PROJECTION_CONFLICT;
        }
        continue;
      }
      if (p->association != KIRINO_SI_ASSOCIATION_BOUND || p->service.value != service.value)
        continue;
      const auto association =
          mmt::associate(current, p->subject.source, p->subject.service_id, p->version, 3);
      const bool historical_subject_still_bound_to_service =
          std::any_of(current.programs.begin(), current.programs.end(), [&](const auto &q) {
            return q->subject == p->subject &&
                   mmt::associate(current, q->subject.source, q->subject.service_id, q->version, 3)
                           .service.value == service.value;
          });
      if (association.state != KIRINO_SI_ASSOCIATION_BOUND &&
          !historical_subject_still_bound_to_service)
        continue;
      if (!selected || selected->offset < p->offset)
        selected = p;
    }
    if (!selected) {
      if (h->gap_serial || h->eviction_overflow ||
          std::any_of(h->evicted_services.begin(), h->evicted_services.end(), [&](auto lost) {
            return lost.source.value == service.source.value && lost.value == service.value;
          })) {
        v.state = KIRINO_PROJECTION_STALE;
        v.reason = KIRINO_PROJECTION_EVICTED;
      }
      return finish();
    }
    result->mmt_publication = selected;
    v.program_observed_offset = selected->offset;
    const auto &s = selected->subject;
    v.program_source = {KIRINO_TRANSPORT_MMT,
                        s.source.table_id,
                        {.mmt = {mmt::context_view(s.source.context), s.source.packet_id}}};
    v.program_subject = {KIRINO_TRANSPORT_MMT,
                         {.mmt = {mmt::context_view(s.source.context), s.source.original_network_id,
                                  s.source.tlv_stream_id, s.service_id}},
                         true};
    v.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
    for (const auto &p : std::span(si->view.programs, si->view.program_count))
      if (p.subject.kind == KIRINO_TRANSPORT_MMT && p.association.service.value == service.value &&
          p.source.value.mmt.packet_id == s.source.packet_id &&
          p.subject.value.mmt.service_id == s.service_id &&
          p.acquisition.state != KIRINO_ACQUISITION_AVAILABLE)
        v.acquisition = p.acquisition;
    // A new version still being collected leaves the published one complete;
    // it projects until the new version replaces it.
    const bool collecting = v.acquisition.state == KIRINO_ACQUISITION_STALE &&
                            v.acquisition.reasons == KIRINO_ACQUISITION_REASON_INCOMPLETE;
    if (v.acquisition.state != KIRINO_ACQUISITION_AVAILABLE &&
        v.acquisition.state != KIRINO_ACQUISITION_ABSENT && !collecting) {
      v.reason = KIRINO_PROJECTION_INCOMPLETE_PROGRAM;
      return finish();
    }
    if (!selected->present && !selected->following) {
      v.state = KIRINO_PROJECTION_ABSENT;
      v.reason = KIRINO_PROJECTION_NO_REASON;
      v.acquisition.state = KIRINO_ACQUISITION_ABSENT;
      return finish();
    }
    int matches = 0;
    bool overlap = false;
    for (size_t i = 0; i < 2; ++i) {
      if (!(i ? selected->following : selected->present))
        continue;
      const auto &event = selected->views[i];
      int64_t begin = 0, end = 0;
      if (!range(event, begin, end))
        continue;
      overlap |= begin < v.utc_upper.value && end > v.utc_lower.value;
      if (begin <= v.utc_lower.value && v.utc_upper.value <= end) {
        v.present = &event;
        ++matches;
      }
    }
    if (matches != 1) {
      v.present = nullptr;
      if (matches > 1 || overlap) {
        v.state = KIRINO_PROJECTION_AMBIGUOUS;
        v.reason = KIRINO_PROJECTION_CONFLICT;
      }
      return finish();
    }
    int64_t begin = 0, end = 0;
    range(*v.present, begin, end);
    int64_t following = INT64_MAX;
    for (size_t i = 0; i < 2; ++i) {
      if (!(i ? selected->following : selected->present))
        continue;
      int64_t next = 0, next_end = 0;
      if (range(selected->views[i], next, next_end) && next >= end && next < following) {
        v.following = &selected->views[i];
        following = next;
      }
    }
    v.state = KIRINO_PROJECTION_KNOWN;
    v.reason = KIRINO_PROJECTION_NO_REASON;
    return finish();
  });
}
} // namespace kirino::timing
