// SPDX-License-Identifier: MPL-2.0
#include "clock_map.hpp"
#include "mmt_clock_journal.hpp"
#include <algorithm>
using namespace kirino::timing;
using namespace kirino::analysis;

namespace {
bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

bool event_range(const KirinoSIEventView &e, int64_t &start, int64_t &end) {
  int64_t duration = 0;
  return e.start_time.valid && e.duration.valid && e.duration.value > 0 &&
         e.start_time.timescale > 0 && e.duration.timescale > 0 &&
         kirino::time::rescale_to_microseconds(e.start_time.value,
                                               {1, uint32_t(e.start_time.timescale)}, start) &&
         kirino::time::rescale_to_microseconds(e.duration.value,
                                               {1, uint32_t(e.duration.timescale)}, duration) &&
         checked_add(start, duration, end);
}
} // namespace

static KirinoStatus project_program(const KirinoSISnapshot *si, const KirinoClockSnapshot *clock,
                                    const KirinoClockPublication *compact, KirinoServiceID service,
                                    KirinoClockStamp stamp, KirinoProgramProjection **out) {
  if (out)
    *out = nullptr;
  if (!si || (!clock && !compact) || !out || !service.value)
    return KIRINO_INVALID_DATA;
  if ((clock && clock->mmt_history) || (compact && compact->mmt_history))
    return project_mmt_program(si, clock, compact, service, stamp, out);
  return kirino::api::boundary([&] {
    auto budget = clock ? clock->budget : compact->budget;
    auto observation = clock ? clock->view.observation : compact->observation;
    auto allocation = reserve_clock(
        budget, {0, 0, sizeof(KirinoProgramProjection) + clock_allocation_overhead, 1});
    auto result = std::make_unique<KirinoProgramProjection>();
    result->reservation = std::move(allocation);
    auto &v = result->view;
    v.observation = observation;
    v.service = service;
    v.presented = stamp.time;
    v.native_epoch = stamp.native_epoch;
    v.presentation_epoch = stamp.presentation_epoch;
    v.reason = KIRINO_PROJECTION_NO_EVIDENCE;
    auto finish = [&] {
      *out = result.release();
      return KIRINO_OK;
    };
    if (!stamp.evidence)
      return finish();
    const auto &e = *stamp.evidence;
    const auto *root = e.origin ? e.origin.get() : &e;
    std::shared_ptr<const KirinoClockEvidence> retained;
    if (clock) {
      auto found = std::find_if(clock->evidence.begin(), clock->evidence.end(),
                                [&](const auto &p) { return p.get() == root; });
      if (found != clock->evidence.end())
        retained = *found;
    } else if (root->journal && root->journal == compact->journal &&
               root->retained_serial >= compact->first_serial &&
               root->retained_serial <= compact->last_serial) {
      // Canonical roots are privately minted and deque removals are
      // prefix-only.
      retained = root->shared_from_this();
    }
    if (!same(e.point.observation, observation) ||
        !same(si->view.acquisition.observation, observation) ||
        service.value != e.point.service.value ||
        service.source.value != e.point.service.source.value ||
        stamp.native_epoch != e.native_epoch || stamp.presentation_epoch != e.presentation_epoch ||
        stamp.time.epoch != e.point.stamp.time.epoch) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    if (!retained) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
      return finish();
    }
    int64_t requested = 0;
    if (!stamp.time.valid || stamp.time.timescale <= 0 ||
        !kirino::time::rescale_to_microseconds(stamp.time.value,
                                               {1, uint32_t(stamp.time.timescale)}, requested) ||
        requested < e.begin_us || requested > e.end_us ||
        (e.end_us > e.begin_us && requested == e.end_us))
      return finish();
    result->evidence = std::move(retained);
    v.track = e.point.track;
    v.interval_id = e.point.interval_id;
    const IntervalState *interval = nullptr;
    if (clock) {
      auto i = std::find_if(clock->states.begin(), clock->states.end(),
                            [&](const auto &p) { return p.view.id == v.interval_id; });
      if (i != clock->states.end())
        interval = &*i;
    } else {
      auto i = std::find_if(compact->intervals.begin(), compact->intervals.end(),
                            [&](const auto &p) { return p->state.view.id == v.interval_id; });
      if (i != compact->intervals.end())
        interval = &(*i)->state;
    }
    if (!interval) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
      return finish();
    }
    v.lower_utc_witness = interval->lower_witness;
    v.upper_utc_witness = interval->upper_witness;
    int64_t begin = 0, end = 0;
    if (checked_sub(interval->view.value.ts.begin.value, e.clock_offset_us, begin) &&
        checked_sub(interval->view.value.ts.end.value, e.clock_offset_us, end)) {
      v.valid_begin = micros(begin);
      v.valid_end = micros(end);
      v.valid_begin.epoch = v.valid_end.epoch = e.native_epoch;
    }
    v.source_origin_proven =
        clock ? clock->view.recording_origin.precision == KIRINO_RECORDING_PRECISION_BOUNDED
              : compact->source_origin_proven;
    auto mapped = project_clock(e, &*interval, requested);
    v.state = mapped.state;
    v.reason = mapped.reason;
    v.utc_lower = mapped.utc_lower;
    v.utc_upper = mapped.utc_upper;
    int64_t uncertainty = 0;
    if (mapped.utc_lower.valid && mapped.utc_upper.valid &&
        checked_sub(mapped.utc_upper.value, mapped.utc_lower.value, uncertainty))
      v.utc_uncertainty = micros(uncertainty);
    if (mapped.state != KIRINO_PROJECTION_KNOWN)
      return finish();
    v.state = KIRINO_PROJECTION_UNKNOWN;
    v.reason = KIRINO_PROJECTION_NO_PROGRAM;
    if (!si->pf_history)
      return finish();
    int64_t source_time = 0;
    if (!checked_add(requested, e.clock_offset_us, source_time))
      return finish();
    std::optional<uint16_t> applicable_onid;
    for (const auto &p : si->pf_history->publications) {
      if (same(p->observation, e.point.observation) && p->service.value == service.value &&
          p->service.source.value == service.source.value && p->sid == e.ts().sid &&
          p->tsid == e.ts().tsid && (!e.ts().onid || p->onid == *e.ts().onid) &&
          p->receive_upper_us &&
          ((p->interval_id == interval->view.id && *p->receive_upper_us <= source_time) ||
           (p->interval_id < interval->view.id &&
            p->offset < interval->view.value.ts.first_pcr_offset))) {
        if (!e.ts().onid && applicable_onid && *applicable_onid != p->onid) {
          v.state = KIRINO_PROJECTION_AMBIGUOUS;
          v.reason = KIRINO_PROJECTION_CONFLICT;
          return finish();
        }
        applicable_onid = p->onid;
        if (!result->publication || (p->eit_pid == 0x27 && result->publication->eit_pid != 0x27) ||
            (p->eit_pid == result->publication->eit_pid && p->offset > result->publication->offset))
          result->publication = p;
      }
    }
    if (result->publication && result->publication->eit_pid != 0x27) {
      for (const auto &lost : si->pf_history->evicted_l)
        if (lost.service.value == service.value &&
            lost.service.source.value == service.source.value && lost.sid == e.ts().sid &&
            lost.tsid == e.ts().tsid && (!e.ts().onid || lost.onid == *e.ts().onid) &&
            ((lost.interval_id == interval->view.id && lost.receive_upper_us <= source_time) ||
             (lost.interval_id < interval->view.id &&
              lost.offset < interval->view.value.ts.first_pcr_offset))) {
          v.state = KIRINO_PROJECTION_STALE;
          v.reason = KIRINO_PROJECTION_EVICTED;
          return finish();
        }
    }
    if (!result->publication) {
      if (std::any_of(si->pf_history->evicted_services.begin(),
                      si->pf_history->evicted_services.end(), [&](const auto &id) {
                        return id.value == service.value && id.source.value == service.source.value;
                      })) {
        v.state = KIRINO_PROJECTION_STALE;
        v.reason = KIRINO_PROJECTION_EVICTED;
      }
      return finish();
    }
    const auto &publication = *result->publication;
    v.program_source = {KIRINO_TRANSPORT_TS, 0x4e, {.ts = {publication.eit_pid}}};
    v.program_subject = {
        KIRINO_TRANSPORT_TS, {.ts = {publication.onid, publication.tsid, publication.sid}}, true};
    v.program_observed_offset = publication.offset;
    v.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
    for (const auto &p : si->roster->programs)
      if (p.subject.actual && p.source.value.ts.pid == publication.eit_pid &&
          p.subject.value.ts.original_network_id == publication.onid &&
          p.subject.value.ts.transport_stream_id == publication.tsid &&
          p.subject.value.ts.service_id == publication.sid &&
          p.acquisition.state != KIRINO_ACQUISITION_AVAILABLE)
        v.acquisition = p.acquisition;
    for (const auto &p : si->roster->programs)
      if (p.subject.actual && p.source.value.ts.pid == publication.eit_pid &&
          p.subject.value.ts.original_network_id == publication.onid &&
          p.subject.value.ts.transport_stream_id == publication.tsid &&
          p.subject.value.ts.service_id == publication.sid && p.has_publication &&
          p.observed_offset > publication.offset &&
          !std::any_of(si->pf_history->publications.begin(), si->pf_history->publications.end(),
                       [&](const auto &retained) {
                         return same(retained->observation, e.point.observation) &&
                                retained->service.value == service.value &&
                                retained->service.source.value == service.source.value &&
                                retained->onid == publication.onid &&
                                retained->tsid == publication.tsid &&
                                retained->sid == publication.sid &&
                                retained->eit_pid == publication.eit_pid &&
                                (retained->offset == p.observed_offset ||
                                 std::find(retained->section_offsets.begin(),
                                           retained->section_offsets.end(),
                                           p.observed_offset) != retained->section_offsets.end());
                       })) {
        v.state = KIRINO_PROJECTION_STALE;
        v.reason = KIRINO_PROJECTION_EVICTED;
        return finish();
      }
    if (publication.content->events.empty()) {
      v.state = KIRINO_PROJECTION_ABSENT;
      v.reason = KIRINO_PROJECTION_NO_REASON;
      if (v.acquisition.state == KIRINO_ACQUISITION_AVAILABLE)
        v.acquisition.state = KIRINO_ACQUISITION_ABSENT;
      return finish();
    }
    bool overlap = false;
    int matches = 0;
    for (const auto &event : publication.content->events) {
      int64_t start = 0, end = 0;
      if (!event.subject.actual || !event_range(event, start, end))
        continue;
      overlap |= start < v.utc_upper.value && end > v.utc_lower.value;
      if (start <= v.utc_lower.value && v.utc_upper.value <= end) {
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
    int64_t current_start = 0, current_end = 0;
    event_range(*v.present, current_start, current_end);
    int64_t following_start = INT64_MAX;
    for (const auto &event : publication.content->events) {
      int64_t start = 0, end = 0;
      if (event.subject.actual && event_range(event, start, end) && start >= current_end &&
          start < following_start) {
        v.following = &event;
        following_start = start;
      }
    }
    v.state = KIRINO_PROJECTION_KNOWN;
    v.reason = KIRINO_PROJECTION_NO_REASON;
    return finish();
  });
}

extern "C" KirinoStatus kirino_program_project(const KirinoSISnapshot *si,
                                               const KirinoClockSnapshot *clock,
                                               KirinoServiceID service, KirinoClockStamp stamp,
                                               KirinoProgramProjection **out) {
  if (!clock) {
    if (out)
      *out = nullptr;
    return KIRINO_INVALID_DATA;
  }
  return project_program(si, clock, nullptr, service, stamp, out);
}

extern "C" KirinoStatus kirino_program_project_publication(const KirinoSISnapshot *si,
                                                           const KirinoClockPublication *clock,
                                                           KirinoServiceID service,
                                                           KirinoClockStamp stamp,
                                                           KirinoProgramProjection **out) {
  if (!clock) {
    if (out)
      *out = nullptr;
    return KIRINO_INVALID_DATA;
  }
  return project_program(si, nullptr, clock, service, stamp, out);
}

extern "C" const KirinoProgramProjectionView *
kirino_program_projection_view(const KirinoProgramProjection *s) {
  return s ? &s->view : nullptr;
}

extern "C" void kirino_program_projection_retain(KirinoProgramProjection *s) {
  if (s)
    ++s->refs;
}

extern "C" void kirino_program_projection_release(KirinoProgramProjection *s) {
  if (s && !--s->refs)
    delete s;
}
