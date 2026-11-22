// SPDX-License-Identifier: MPL-2.0
#include "collector.hpp"
#include "event_journal.hpp"
#include "resource_access.hpp"
using namespace kirino::broadcast;

namespace {
KirinoBroadcastCursor current_cursor(const KirinoBroadcast &b) {
  return {b.observation, b.generation, KIRINO_BROADCAST_EVENT_JOURNAL, 1, 0, 0, false};
}

uint32_t scope_change(const KirinoBroadcast &b, KirinoObservationID observation, uint64_t request) {
  if (b.observation.source.value != observation.source.value ||
      b.observation.acquisition_epoch != observation.acquisition_epoch)
    return KIRINO_BROADCAST_GAP_SOURCE_CHANGED;
  return b.generation != request ? KIRINO_BROADCAST_GAP_REQUEST_CHANGED
                                 : KIRINO_BROADCAST_GAP_TRANSPORT;
}
} // namespace

extern "C" {
KirinoStatus kirino_broadcast_events(KirinoBroadcast *b, const KirinoBroadcastCursor *cursor,
                                     size_t maximum, KirinoBroadcastEventPage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    KirinoObservationID observation;
    uint64_t request, loss;
    bool enabled, ready;
    KirinoBroadcastCursor fresh;
    {
      std::lock_guard control(b->ingress_mutex);
      observation = b->observation;
      request = b->generation;
      loss = b->loss_generation;
      enabled = (b->request.mask & KIRINO_BROADCAST_EVENTS) != 0;
      ready = b->processed_generation == b->generation && b->events &&
              b->load_publication()->loss_generation == loss;
      fresh = current_cursor(*b);
    }
    std::unique_ptr<KirinoBroadcastEventPage> page;
    if (enabled && ready) {
      page = b->events->page(cursor, maximum);
      page->view.coverage = b->event_state();
    } else {
      auto lease = b->budget->reserve(sizeof(KirinoBroadcastEventPage) + 128, nullptr, true);
      page = std::make_unique<KirinoBroadcastEventPage>();
      page->lease = std::move(lease);
      page->view.next_cursor = cursor ? *cursor : fresh;
      page->view.end = enabled ? KIRINO_BROADCAST_EVENT_PAGE_END : KIRINO_BROADCAST_EVENT_DISABLED;
      if (!enabled)
        page->view.gap.reasons = KIRINO_BROADCAST_GAP_DISABLED;
      else if (cursor) {
        page->view.end = KIRINO_BROADCAST_EVENT_STALE;
        page->view.gap.reasons = scope_change(*b, cursor->observation, cursor->request_revision);
      }
    }
    {
      std::lock_guard control(b->ingress_mutex);
      if (b->generation != request || b->loss_generation != loss) {
        page->events.clear();
        page->owners.clear();
        page->view.events = nullptr;
        page->view.event_count = 0;
        page->view.has_more = false;
        page->view.end = KIRINO_BROADCAST_EVENT_STALE;
        page->view.gap.reasons |= scope_change(*b, observation, request);
      }
    }
    page->budget = b->budget;
    *out = page.release();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_resynchronize(KirinoBroadcast *b, KirinoBroadcastBaseline **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    uint64_t request, loss;
    bool enabled, ready;
    KirinoObservationID observation;
    std::shared_ptr<const Publication> root;
    KirinoBroadcastCursor cursor;
    {
      std::lock_guard control(b->ingress_mutex);
      root = b->load_publication();
      request = b->generation;
      loss = b->loss_generation;
      observation = b->observation;
      enabled = (b->request.mask & KIRINO_BROADCAST_EVENTS) != 0;
      ready = enabled && b->processed_generation == request && b->events &&
              root->loss_generation == loss;
      cursor = ready ? b->events->cursor() : current_cursor(*b);
    }
    auto count = ready ? b->events->baseline_count() : 0;
    auto lease =
        b->budget->reserve(sizeof(KirinoBroadcastBaseline) + 128 +
                               count * (sizeof(BaselineNPT) + sizeof(KirinoBroadcastEventView)),
                           nullptr, true);
    auto baseline = std::make_unique<KirinoBroadcastBaseline>();
    baseline->lease = std::move(lease);
    baseline->catalog = root->catalog;
    baseline->catalog_view = {root->summary.stamp,
                              root->summary.requested_mask,
                              root->summary.observed_mask,
                              root->summary.catalog,
                              root->catalog_revision,
                              root->catalog ? root->catalog->services.data() : nullptr,
                              root->catalog ? root->catalog->services.size() : 0,
                              root->catalog ? root->catalog->bits.data() : nullptr,
                              root->catalog ? root->catalog->bits.size() : 0};
    baseline->view.catalog = &baseline->catalog_view;
    baseline->view.stamp = root->summary.stamp;
    baseline->view.cursor = cursor;
    baseline->view.coverage = ready ? b->event_state() : KirinoAcquisitionItem{};
    baseline->view.state = !enabled ? KIRINO_BROADCAST_ACCESS_DISABLED
                           : ready  ? KIRINO_BROADCAST_ACCESS_AVAILABLE
                                    : KIRINO_BROADCAST_ACCESS_PENDING;
    if (ready) {
      baseline->reference_values = b->events->baseline();
      baseline->views.reserve(count);
      for (const auto &reference : baseline->reference_values)
        baseline->views.push_back(npt_view(reference));
    }
    baseline->view.npt_references = baseline->views.data();
    baseline->view.npt_reference_count = baseline->views.size();
    {
      std::lock_guard control(b->ingress_mutex);
      if (b->generation != request || b->loss_generation != loss)
        baseline->view.state = KIRINO_BROADCAST_ACCESS_STALE;
    }
    baseline->budget = b->budget;
    *out = baseline.release();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_event_page_reserve_copied_bytes(const KirinoBroadcastEventPage *p,
                                                              size_t bytes,
                                                              KirinoInformationBytes **out) {
  return reserve_copy(p ? p->budget : nullptr, bytes, out);
}

KirinoStatus kirino_broadcast_baseline_reserve_copied_bytes(const KirinoBroadcastBaseline *p,
                                                            size_t bytes,
                                                            KirinoInformationBytes **out) {
  return reserve_copy(p ? p->budget : nullptr, bytes, out);
}

void kirino_broadcast_event_page_retain(KirinoBroadcastEventPage *p) {
  if (p)
    ++p->references;
}

void kirino_broadcast_event_page_release(KirinoBroadcastEventPage *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoBroadcastEventPageView *
kirino_broadcast_event_page_view(const KirinoBroadcastEventPage *p) {
  return p ? &p->view : nullptr;
}

void kirino_broadcast_baseline_retain(KirinoBroadcastBaseline *p) {
  if (p)
    ++p->references;
}

void kirino_broadcast_baseline_release(KirinoBroadcastBaseline *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoBroadcastBaselineView *
kirino_broadcast_baseline_view(const KirinoBroadcastBaseline *p) {
  return p ? &p->view : nullptr;
}
}

namespace {
constexpr int64_t event_modulus = int64_t{1} << 33;

int64_t event_delta(uint64_t value, uint64_t reference) {
  auto delta = int64_t(value & (event_modulus - 1)) - int64_t(reference & (event_modulus - 1));
  if (delta > event_modulus / 2)
    delta -= event_modulus;
  if (delta < -event_modulus / 2)
    delta += event_modulus;
  return delta;
}

bool event_time_valid(KirinoTime t) { return t.valid && t.timescale > 0; }

KirinoEventEligibility event_reached(KirinoTime target, KirinoTime current) {
  if (!event_time_valid(target) || !event_time_valid(current))
    return KIRINO_EVENT_PENDING;
  return __int128(current.value) * target.timescale >= __int128(target.value) * current.timescale
             ? KIRINO_EVENT_DUE
             : KIRINO_EVENT_PENDING;
}

int event_bcd(uint64_t raw) {
  const auto value = unsigned(raw & 255);
  return (value >> 4) > 9 || (value & 15) > 9 ? -1 : int((value >> 4) * 10 + (value & 15));
}
} // namespace

extern "C" KirinoEventTime kirino_broadcast_event_time_decode(KirinoBroadcastEventTimeView raw) {
  KirinoEventTime result{};
  result.kind = KIRINO_EVENT_TIME_UNKNOWN;
  result.raw_mode = raw.raw_mode;
  result.raw_value = raw.raw_value;
  switch (raw.kind) {
  case KIRINO_BROADCAST_TIME_IMMEDIATE:
    result.kind = KIRINO_EVENT_TIME_IMMEDIATE;
    break;
  case KIRINO_BROADCAST_TIME_NPT:
    if (raw.raw_value < uint64_t(event_modulus))
      result.kind = KIRINO_EVENT_TIME_NPT;
    break;
  case KIRINO_BROADCAST_TIME_UTC_JST_MJD: {
    const auto hour = event_bcd(raw.raw_value >> 16);
    const auto minute = event_bcd(raw.raw_value >> 8);
    const auto second = event_bcd(raw.raw_value);
    if (raw.raw_value >> 40 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 ||
        second > 59)
      break;
    const auto seconds = (int64_t(raw.raw_value >> 24) - 40587) * 86400 + hour * 3600 +
                         minute * 60 + second - 9 * 3600;
    result.kind =
        raw.raw_mode == 1 ? KIRINO_EVENT_TIME_RECORDING_UTC : KIRINO_EVENT_TIME_BROADCAST_UTC;
    result.time = {seconds, 1, 0, true};
    break;
  }
  case KIRINO_BROADCAST_TIME_RELATIVE: {
    const auto hour = event_bcd(raw.raw_value >> 28);
    const auto minute = event_bcd(raw.raw_value >> 20);
    const auto second = event_bcd(raw.raw_value >> 12);
    const auto ms = raw.raw_value & 4095;
    if (raw.raw_value >> 36 || hour < 0 || minute < 0 || minute > 59 || second < 0 || second > 59 ||
        (ms >> 8) > 9 || ((ms >> 4) & 15) > 9 || (ms & 15) > 9)
      break;
    result.kind = KIRINO_EVENT_TIME_RELATIVE;
    result.time = {(hour * 3600 + minute * 60 + second) * int64_t{1000} +
                       int64_t((ms >> 8) * 100 + ((ms >> 4) & 15) * 10 + (ms & 15)),
                   1000, 0, true};
    break;
  }
  default:
    break;
  }
  return result;
}

extern "C" KirinoEventEligibility kirino_broadcast_npt_project(KirinoBroadcastNPTView ref,
                                                               uint64_t stc, int64_t *value) {
  if (ref.post_discontinuity)
    return KIRINO_EVENT_PENDING;
  if (!value || !ref.scale_denominator)
    return KIRINO_EVENT_UNSUPPORTED;
  const auto projected =
      __int128(ref.npt_reference) + __int128(event_delta(stc, ref.stc_reference_90khz)) *
                                        ref.scale_numerator / ref.scale_denominator;
  if (projected < INT64_MIN || projected > INT64_MAX)
    return KIRINO_EVENT_UNSUPPORTED;
  *value = int64_t(projected);
  return KIRINO_EVENT_DUE;
}

extern "C" KirinoEventEligibility kirino_broadcast_event_time_eligibility(
    KirinoEventTime time, uint64_t completion, KirinoEventClock clock,
    const KirinoBroadcastNPTView *reference, bool has_reference_completion,
    uint64_t reference_completion) {
  if (clock.paused || !event_time_valid(clock.position) || clock.source_offset < completion)
    return KIRINO_EVENT_PENDING;
  switch (time.kind) {
  case KIRINO_EVENT_TIME_IMMEDIATE:
    return KIRINO_EVENT_DUE;
  case KIRINO_EVENT_TIME_RECORDING_POSITION:
    return event_reached(time.time, clock.recording_position);
  case KIRINO_EVENT_TIME_RECORDING_UTC:
    if (!clock.recording_utc_bounded)
      return KIRINO_EVENT_PENDING;
    [[fallthrough]];
  case KIRINO_EVENT_TIME_BROADCAST_UTC:
    return event_reached(time.time, clock.utc_lower);
  case KIRINO_EVENT_TIME_RELATIVE: {
    if (!event_time_valid(clock.program_start_utc) || !event_time_valid(clock.utc_lower) ||
        !event_time_valid(time.time))
      return KIRINO_EVENT_PENDING;
    // Compare the sum without rounding into either input timescale.
    const auto lhs =
        __int128(clock.utc_lower.value) * clock.program_start_utc.timescale * time.time.timescale;
    const auto rhs = (__int128(clock.program_start_utc.value) * time.time.timescale +
                      __int128(time.time.value) * clock.program_start_utc.timescale) *
                     clock.utc_lower.timescale;
    return lhs >= rhs ? KIRINO_EVENT_DUE : KIRINO_EVENT_PENDING;
  }
  case KIRINO_EVENT_TIME_NPT: {
    if (!clock.has_stc || !reference)
      return KIRINO_EVENT_PENDING;
    auto ref = *reference;
    if (ref.post_discontinuity && has_reference_completion &&
        clock.interval_first_pcr_offset > reference_completion)
      ref.post_discontinuity = false;
    int64_t value = 0;
    const auto status = kirino_broadcast_npt_project(ref, clock.stc_90khz, &value);
    if (status != KIRINO_EVENT_DUE)
      return status;
    const auto delta = event_delta(uint64_t(value), time.raw_value);
    const bool descending = int32_t(ref.scale_numerator) * ref.scale_denominator < 0;
    return (descending ? delta <= 0 : delta >= 0) ? KIRINO_EVENT_DUE : KIRINO_EVENT_PENDING;
  }
  default:
    return KIRINO_EVENT_PENDING;
  }
}
