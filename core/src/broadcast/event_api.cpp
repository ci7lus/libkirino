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
