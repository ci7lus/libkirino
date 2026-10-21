// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast/raw_journal.hpp"
#include <algorithm>
using namespace kirino::broadcast;

namespace {
KirinoBroadcastLimits normalized(KirinoBroadcastLimits l) {
#define DEFAULT(name, value)                                                                       \
  if (!l.name)                                                                                     \
  l.name = value
  DEFAULT(max_retained_bytes, 64 * 1024 * 1024);
  DEFAULT(max_handles, 128);
  DEFAULT(max_ingress_sections, 256);
  DEFAULT(max_ingress_bytes, 1024 * 1024);
  DEFAULT(max_process_sections, 32);
  DEFAULT(max_services, 16);
  DEFAULT(max_components, 64);
  DEFAULT(max_modules, 256);
  DEFAULT(max_blocks_per_module, 4096);
  DEFAULT(max_wire_module_bytes, 4 * 1024 * 1024);
  DEFAULT(max_expanded_module_bytes, 4 * 1024 * 1024);
  DEFAULT(max_metadata_bytes, 8 * 1024 * 1024);
  DEFAULT(max_resources, 4096);
  DEFAULT(max_module_resources, 1024);
  DEFAULT(max_multipart_depth, 8);
  DEFAULT(max_raw_sections, 512);
  DEFAULT(max_raw_bytes, 2 * 1024 * 1024);
  DEFAULT(max_raw_page_sections, 64);
  DEFAULT(max_raw_page_bytes, 256 * 1024);
  DEFAULT(max_events, 2048);
  DEFAULT(max_event_bytes, 2 * 1024 * 1024);
  DEFAULT(max_dedupe_records, 2048);
  DEFAULT(max_dedupe_bytes, 2 * 1024 * 1024);
  DEFAULT(max_changes, 256);
  DEFAULT(max_reservations, 8);
  DEFAULT(max_waiters, 8);
  DEFAULT(max_copied_bytes, 16 * 1024 * 1024);
  DEFAULT(max_subscribers, 8);
  DEFAULT(max_subscriber_events, 256);
  DEFAULT(max_subscriber_bytes, 256 * 1024);
#undef DEFAULT
  if (l.max_services > 16 || l.max_components > 64 || l.max_ingress_sections > 65536 ||
      l.max_modules > 65536 || l.max_blocks_per_module > 65536 || l.max_raw_page_sections > 65536 ||
      l.max_services > SIZE_MAX / 1024 ||
      l.max_components > SIZE_MAX / (sizeof(KirinoBroadcastComponentView) + 256))
    throw kirino::api::Error{KIRINO_LIMIT};
  return l;
}

template <class T> std::vector<T> filter(const T *p, size_t count, size_t max) {
  if ((!p && count) || count > max)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  std::vector<T> out;
  if (count)
    out.assign(p, p + count);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}
} // namespace

extern "C" {
KirinoStatus kirino_broadcast_create(const KirinoBroadcastLimits *limits, KirinoBroadcast **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    *out = new KirinoBroadcast(normalized(limits ? *limits : KirinoBroadcastLimits{}));
    return KIRINO_OK;
  });
}

void kirino_broadcast_retain(KirinoBroadcast *p) {
  if (p)
    ++p->references;
}

void kirino_broadcast_release(KirinoBroadcast *p) {
  if (p && --p->references == 0)
    delete p;
}

KirinoStatus kirino_analysis_set_broadcast(KirinoAnalysis *a, KirinoBroadcast *b,
                                           const KirinoBroadcastRequest *r) {
  if (!a || (b && !r))
    return KIRINO_INVALID_DATA;
  bool claimed = false;
  return kirino::api::boundary(
      [&] {
        std::unique_ptr<KirinoBroadcast, decltype(&kirino_broadcast_release)> retained(
            nullptr, kirino_broadcast_release);
        CatalogRequest request;
        if (b) {
          if (r->mask & ~15u)
            return KIRINO_INVALID_DATA;
          request.mask = r->mask;
          request.services = filter(r->services, r->service_count, b->limits.max_services);
          request.components =
              filter(r->component_tags, r->component_count, b->limits.max_components);
          request.raw_pids = filter(r->raw_pids, r->raw_pid_count, 64);
          for (auto pid : request.raw_pids)
            if (pid >= 0x1fff)
              return KIRINO_INVALID_DATA;
          {
            std::lock_guard lock(b->ingress_mutex);
            if (b->attached && b->attached != a)
              return KIRINO_INVALID_DATA;
            claimed = !b->attached;
            b->attached = a;
          }
          b->configure(a->summary.observation, std::move(request));
          kirino_broadcast_retain(b);
          retained.reset(b);
        }
        if (auto old = a->broadcast) {
          if (old != b) {
            old->configure(a->summary.observation, {});
            std::lock_guard lock(old->ingress_mutex);
            old->attached = nullptr;
          }
          kirino_broadcast_release(old);
        }
        a->broadcast = retained.release();
        a->update_broadcast_subscriptions();
        return KIRINO_OK;
      },
      [&](KirinoStatus) noexcept {
        if (b && claimed && a->broadcast != b) {
          std::lock_guard lock(b->ingress_mutex);
          if (b->attached == a)
            b->attached = nullptr;
        }
      });
}

KirinoStatus kirino_broadcast_process(KirinoBroadcast *b, size_t count) {
  if (!b)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    b->process(count);
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_query(const KirinoBroadcast *b, KirinoBroadcastSummary *out) {
  if (!b || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    {
      std::lock_guard lock(b->ingress_mutex);
      auto root = b->load_publication();
      *out = root->summary;
      if (root->loss_generation != b->loss_generation && b->request.mask) {
        if (b->request.mask & KIRINO_BROADCAST_RESOURCES)
          out->resources = {KIRINO_ACQUISITION_STALE, b->gap_reasons};
        if (b->request.mask & KIRINO_BROADCAST_RAW)
          out->raw = {KIRINO_ACQUISITION_STALE, b->gap_reasons};
        if (b->request.mask & KIRINO_BROADCAST_CATALOG)
          out->catalog = {KIRINO_ACQUISITION_STALE,
                          b->gap_reasons | KIRINO_ACQUISITION_REASON_INCOMPLETE};
        out->stamp.state_revision = b->state_serial;
      }
      out->ingress_gaps = b->diagnostics.ingress_dropped;
    }
    out->retained_bytes = b->budget->retained_bytes();
    out->outstanding_handles = b->budget->handle_count();
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_diagnostics(const KirinoBroadcast *b,
                                          KirinoBroadcastDiagnostics *out) {
  if (!b || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard lock(b->ingress_mutex);
    *out = b->diagnostics;
    return KIRINO_OK;
  });
}

KirinoStatus kirino_broadcast_snapshot(KirinoBroadcast *b, uint64_t,
                                       KirinoBroadcastSnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto s = std::make_unique<KirinoBroadcastSnapshot>();
    s->lease = b->budget->reserve(sizeof(KirinoBroadcastSnapshot), nullptr, true);
    std::lock_guard lock(b->ingress_mutex);
    auto root = b->load_publication();
    s->content = root->catalog;
    s->view.stamp = root->summary.stamp;
    s->view.requested_mask = root->summary.requested_mask;
    s->view.observed_mask = root->summary.observed_mask;
    s->view.catalog = root->summary.catalog;
    if (root->loss_generation != b->loss_generation &&
        (b->request.mask & KIRINO_BROADCAST_CATALOG)) {
      s->view.catalog = {KIRINO_ACQUISITION_STALE,
                         b->gap_reasons | KIRINO_ACQUISITION_REASON_INCOMPLETE};
      s->view.stamp.state_revision = b->state_serial;
    }
    if (s->content) {
      s->view.services = s->content->services.data();
      s->view.service_count = s->content->services.size();
      s->view.bits = s->content->bits.data();
      s->view.bit_count = s->content->bits.size();
    }
    *out = s.release();
    return KIRINO_OK;
  });
}

void kirino_broadcast_snapshot_retain(KirinoBroadcastSnapshot *p) {
  if (p)
    ++p->references;
}

void kirino_broadcast_snapshot_release(KirinoBroadcastSnapshot *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoBroadcastSnapshotView *
kirino_broadcast_snapshot_view(const KirinoBroadcastSnapshot *p) {
  return p ? &p->view : nullptr;
}

KirinoStatus kirino_broadcast_raw(KirinoBroadcast *b, const KirinoRawRequest *r,
                                  KirinoRawPage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b || !r || (r->has_pid && r->pid >= 0x1fff))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::shared_ptr<RawJournal> journal;
    KirinoObservationID observation;
    uint64_t generation;
    bool enabled;
    {
      std::lock_guard lock(b->ingress_mutex);
      journal = b->load_publication()->raw;
      observation = b->observation;
      generation = b->generation;
      enabled = (b->request.mask & KIRINO_BROADCAST_RAW) != 0;
    }
    std::unique_ptr<KirinoRawPage> page;
    if (enabled && journal)
      page = journal->read(*r);
    else {
      page = std::make_unique<KirinoRawPage>();
      page->lease = b->budget->reserve(sizeof(KirinoRawPage), nullptr, true);
      page->view.next_cursor.observation = observation;
      page->view.next_cursor.request_revision = generation;
      page->view.next_cursor.journal = KIRINO_BROADCAST_RAW_JOURNAL;
      page->view.next_cursor.next_sequence = 1;
      page->view.next_cursor.filter_identity = raw_filter_identity(*r);
      page->view.coverage.state = KIRINO_ACQUISITION_UNOBSERVED;
      page->view.gap.first_available_sequence = 1;
      page->view.end = enabled ? KIRINO_RAW_PAGE_END : KIRINO_RAW_DISABLED;
      if (!enabled)
        page->view.gap.reasons = KIRINO_BROADCAST_GAP_DISABLED;
      if (enabled && r->deadline_uptime_ns && kirino_broadcast_uptime_ns() >= r->deadline_uptime_ns)
        page->view.end = KIRINO_RAW_DEADLINE;
    }
    if (r->has_cursor && !r->resynchronize && !journal) {
      auto foreign = raw_cursor_gap(r->cursor, observation, generation, raw_filter_identity(*r));
      if (foreign) {
        page->view.end = KIRINO_RAW_STALE;
        page->view.coverage.state = KIRINO_ACQUISITION_STALE;
        page->view.gap.reasons |= foreign;
      } else if (r->cursor.next_sequence != 1 || r->cursor.loss_revision)
        return KIRINO_INVALID_DATA;
    }
    {
      std::lock_guard lock(b->ingress_mutex);
      if (b->generation != generation) {
        page->view.section_count = 0;
        page->view.sections = nullptr;
        page->view.end = KIRINO_RAW_STALE;
        page->view.coverage = {KIRINO_ACQUISITION_STALE, 0};
        page->view.gap.reasons |= KIRINO_BROADCAST_GAP_REQUEST_CHANGED;
      } else if (b->load_publication()->loss_generation != b->loss_generation && enabled) {
        page->view.gap.reasons |= KIRINO_BROADCAST_GAP_OVERFLOW;
        page->view.coverage = {KIRINO_ACQUISITION_PARTIAL, 0};
      }
    }
    *out = page.release();
    return KIRINO_OK;
  });
}

void kirino_raw_page_retain(KirinoRawPage *p) {
  if (p)
    ++p->references;
}

void kirino_raw_page_release(KirinoRawPage *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoRawPageView *kirino_raw_page_view(const KirinoRawPage *p) {
  return p ? &p->view : nullptr;
}
}
