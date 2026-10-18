// SPDX-License-Identifier: MPL-2.0
#include "clock_map.hpp"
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

extern "C" KirinoStatus kirino_program_project(const KirinoSISnapshot *si,
                                               const KirinoClockSnapshot *clock,
                                               KirinoServiceID service, KirinoClockStamp stamp,
                                               KirinoProgramProjection **out) {
  if (out)
    *out = nullptr;
  if (!si || !clock || !out || !service.value)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto result = std::make_unique<KirinoProgramProjection>();
    result->reservation = std::make_unique<Reservation>(
        clock->budget, Usage{0, 0, sizeof(KirinoProgramProjection) + 64, 1});
    auto &v = result->view;
    v.observation = clock->view.observation;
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
    auto found = std::find_if(clock->evidence.begin(), clock->evidence.end(),
                              [&](const auto &p) { return p.get() == root; });
    if (!same(e.point.observation, clock->view.observation) ||
        !same(si->view.acquisition.observation, clock->view.observation) ||
        service.value != e.point.service.value ||
        service.source.value != e.point.service.source.value ||
        stamp.native_epoch != e.native_epoch || stamp.presentation_epoch != e.presentation_epoch ||
        stamp.time.epoch != e.point.stamp.time.epoch) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_FOREIGN_SCOPE;
      return finish();
    }
    if (found == clock->evidence.end()) {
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
    result->evidence = *found;
    v.track = e.point.track;
    v.interval_id = e.point.interval_id;
    auto interval = std::find_if(clock->states.begin(), clock->states.end(),
                                 [&](const auto &i) { return i.view.id == v.interval_id; });
    if (interval == clock->states.end()) {
      v.state = KIRINO_PROJECTION_STALE;
      v.reason = KIRINO_PROJECTION_EVICTED;
      return finish();
    }
    v.lower_utc_witness = interval->lower_witness;
    v.upper_utc_witness = interval->upper_witness;
    int64_t begin = 0, end = 0;
    if (checked_sub(interval->view.begin.value, e.clock_offset_us, begin) &&
        checked_sub(interval->view.end.value, e.clock_offset_us, end)) {
      v.valid_begin = micros(begin);
      v.valid_end = micros(end);
      v.valid_begin.epoch = v.valid_end.epoch = e.native_epoch;
    }
    v.source_origin_proven = clock->view.recording_start_utc_lower.valid;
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
    std::optional<uint16_t> applicable_onid;
    for (const auto &p : si->pf_history->publications) {
      if (same(p->observation, e.point.observation) && p->service.value == service.value &&
          p->sid == e.sid && p->tsid == e.tsid && (!e.onid || p->onid == *e.onid) &&
          p->offset <= root->point.physical_offset) {
        if (!e.onid && applicable_onid && *applicable_onid != p->onid) {
          v.state = KIRINO_PROJECTION_AMBIGUOUS;
          v.reason = KIRINO_PROJECTION_CONFLICT;
          return finish();
        }
        applicable_onid = p->onid;
        if (!result->publication || p->offset > result->publication->offset)
          result->publication = p;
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
    v.program_observed_offset = publication.offset;
    v.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
    for (const auto &p : si->roster->programs)
      if (p.actual && p.original_network_id == publication.onid &&
          p.transport_stream_id == publication.tsid && p.service_id == publication.sid &&
          p.acquisition.state != KIRINO_ACQUISITION_AVAILABLE)
        v.acquisition = p.acquisition;
    for (const auto &p : si->roster->programs)
      if (p.actual && p.original_network_id == publication.onid &&
          p.transport_stream_id == publication.tsid && p.service_id == publication.sid &&
          p.has_publication && p.observed_offset > publication.offset &&
          p.observed_offset <= root->point.physical_offset) {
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
      if (!event.actual || !event_range(event, start, end))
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
      if (event.actual && event_range(event, start, end) && start >= current_end &&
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
