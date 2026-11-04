// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast/limits.hpp"
#include "broadcast/raw_journal.hpp"
#include "broadcast/resource_access.hpp"
#include <algorithm>
using namespace kirino::broadcast;

namespace {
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

KirinoStatus kirino::analysis::TSState::set_broadcast(KirinoBroadcast *b,
                                                      const KirinoBroadcastRequest *r) {
  auto *a = this;
  if (b && !r)
    return KIRINO_INVALID_DATA;
  if (!b && !a->broadcast)
    return KIRINO_OK;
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

extern "C" {
KirinoStatus kirino_broadcast_create(const KirinoBroadcastLimits *limits, KirinoBroadcast **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    *out = new KirinoBroadcast(normalize_limits(limits ? *limits : KirinoBroadcastLimits{}));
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
  if (!a)
    return KIRINO_INVALID_DATA;
  return a->ts() ? a->ts()->set_broadcast(b, r) : KIRINO_UNSUPPORTED;
}

KirinoStatus kirino_broadcast_process(KirinoBroadcast *b, size_t count, size_t *remaining) {
  if (!b)
    return KIRINO_INVALID_DATA;
  auto status = kirino::api::boundary(
      [&] {
        b->process(count);
        return KIRINO_OK;
      },
      [&](KirinoStatus status) noexcept {
        if (status == KIRINO_LIMIT || status == KIRINO_NO_MEMORY)
          b->note_gap(KIRINO_ACQUISITION_REASON_LIMIT);
      });
  if (remaining) {
    std::lock_guard lock(b->ingress_mutex);
    *remaining = b->ingress.size();
  }
  return status;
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
        if (b->request.mask & KIRINO_BROADCAST_EVENTS)
          out->events = {KIRINO_ACQUISITION_STALE, b->gap_reasons};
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
    s->budget = b->budget;
    s->lease = b->budget->reserve(sizeof(KirinoBroadcastSnapshot), nullptr, true);
    std::lock_guard lock(b->ingress_mutex);
    auto root = b->load_publication();
    s->content = root->catalog;
    s->view.catalog_revision = root->catalog_revision;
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
extern "C" {
KirinoStatus kirino_broadcast_changes(KirinoBroadcast *b, const KirinoBroadcastCursor *cursor,
                                      KirinoBroadcastDelta **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!b || (cursor &&
             (cursor->journal != KIRINO_BROADCAST_CHANGE_JOURNAL || cursor->filter_identity != 0)))
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard serial(b->process_mutex);
    BroadcastWorkScope measured{b->work_counters};
    auto delta = std::make_unique<KirinoBroadcastDelta>();
    delta->budget = b->budget;
    bool current;
    {
      std::lock_guard control(b->ingress_mutex);
      auto root = b->load_publication();
      delta->view.summary = root->summary;
      current =
          b->processed_generation == b->generation && root->loss_generation == b->loss_generation;
      delta->view.next_cursor = {
          b->observation, b->generation, KIRINO_BROADCAST_CHANGE_JOURNAL, b->next_change, 0,
          b->change_loss, false};
      if (!b->request.mask)
        delta->view.gap.reasons |= KIRINO_BROADCAST_GAP_DISABLED;
      if (!current && b->request.mask)
        delta->view.gap.reasons |= KIRINO_BROADCAST_GAP_TRANSPORT;
    }
    auto &view = delta->view;
    auto query_status = kirino_broadcast_query(b, &view.summary);
    if (query_status != KIRINO_OK)
      return query_status;
    auto first = b->changes.empty() ? b->next_change : b->changes[b->change_head].sequence;
    view.gap.first_available_sequence = first;
    view.gap.last_available_sequence = b->next_change - 1;
    if (cursor) {
      const auto &scope = view.next_cursor;
      if (cursor->observation.source.value != scope.observation.source.value ||
          cursor->observation.acquisition_epoch != scope.observation.acquisition_epoch)
        view.gap.reasons |= KIRINO_BROADCAST_GAP_SOURCE_CHANGED;
      if (cursor->request_revision != scope.request_revision)
        view.gap.reasons |= KIRINO_BROADCAST_GAP_REQUEST_CHANGED;
      if (cursor->loss_revision != scope.loss_revision || cursor->resynchronizing)
        view.gap.reasons |= KIRINO_BROADCAST_GAP_OVERFLOW;
      if (!view.gap.reasons && (cursor->next_sequence > b->next_change || !cursor->next_sequence))
        return KIRINO_INVALID_DATA;
      if (cursor->next_sequence < first) {
        view.gap.reasons |= KIRINO_BROADCAST_GAP_EVICTED;
        view.gap.has_lost_range = true;
        view.gap.first_lost_sequence = cursor->next_sequence;
        view.gap.last_lost_sequence = first - 1;
      }
    }
    view.resync_required = view.gap.reasons != 0;
    view.next_cursor.resynchronizing = view.resync_required;
    size_t capacity =
        view.resync_required ? 0
        : cursor ? std::min<uint64_t>(b->changes.size(), b->next_change - cursor->next_sequence)
                 : (current ? b->carousel_modules : 0);
    const size_t dii_capacity = view.resync_required ? 0 : cursor ? 0 : b->carousels.size();
    delta->lease = b->budget->reserve(
        sizeof(KirinoBroadcastDelta) + capacity * sizeof(KirinoBroadcastModuleChange) +
            dii_capacity * (sizeof(KirinoBroadcastDIIComponentView) +
                            sizeof(std::shared_ptr<const DIIProjection>)) +
            64,
        nullptr, true);
    delta->modules.reserve(capacity);
    delta->diis.reserve(dii_capacity);
    delta->dii_owners.reserve(dii_capacity);
    std::map<KirinoBroadcast::CarouselKey, DIIIdentity> touched_diis;
    std::unique_ptr<BroadcastLease> dii_workspace;
    kirino::analysis::count_work(cursor ? kirino::analysis::Work::delta_reads
                                        : kirino::analysis::Work::full_reads);
    if (!view.resync_required) {
      if (!cursor) {
        view.catalog_changed = true;
        for (auto &[scope, entry] : b->carousels) {
          (void)scope;
          auto dii = b->project_dii(entry);
          delta->diis.push_back(dii->view);
          delta->dii_owners.push_back(std::move(dii));
          for (const auto &info : entry.state->module_list().modules)
            if (auto key = entry.state->module_key(info.module_id))
              delta->modules.push_back(b->module_summary(*key));
        }
      } else {
        const auto first =
            b->changes.empty() ? b->next_change : b->changes[b->change_head].sequence;
        const auto begin = size_t(std::min<uint64_t>(
            b->changes.size(), cursor->next_sequence > first ? cursor->next_sequence - first : 0));
        for (size_t i = begin; i < b->changes.size(); ++i) {
          kirino::analysis::count_work(kirino::analysis::Work::change_visits);
          const auto &record = b->changes[(b->change_head + i) % b->changes.size()];
          if (record.sequence < cursor->next_sequence)
            continue;
          if (record.catalog)
            view.catalog_changed = true;
          else if (record.dii) {
            const auto &id = *record.dii;
            KirinoBroadcast::CarouselKey key{id.service.value, id.component_tag, id.pid};
            if (!touched_diis.contains(key)) {
              const auto bytes =
                  (touched_diis.size() + 1) * (sizeof(decltype(touched_diis)::value_type) + 96);
              if (dii_workspace)
                dii_workspace->resize(bytes);
              else
                dii_workspace = b->budget->reserve(bytes);
            }
            touched_diis.insert_or_assign(key, id);
          } else
            delta->modules.push_back(record.module);
        }
        delta->lease->resize(sizeof(KirinoBroadcastDelta) +
                             capacity * sizeof(KirinoBroadcastModuleChange) +
                             touched_diis.size() * (sizeof(KirinoBroadcastDIIComponentView) +
                                                    sizeof(std::shared_ptr<const DIIProjection>)) +
                             64);
        delta->diis.reserve(touched_diis.size());
        delta->dii_owners.reserve(touched_diis.size());
        for (const auto &[key, identity] : touched_diis) {
          auto entry = b->carousels.find(key);
          if (entry != b->carousels.end()) {
            auto dii = b->project_dii(entry->second);
            delta->diis.push_back(dii->view);
            delta->dii_owners.push_back(std::move(dii));
          } else {
            KirinoBroadcastDIIComponentView deleted{};
            deleted.observation = view.next_cursor.observation;
            deleted.request_revision = view.next_cursor.request_revision;
            deleted.service = identity.service;
            deleted.service_id = identity.service_id;
            deleted.pid = identity.pid;
            deleted.component_tag = identity.component_tag;
            deleted.deleted = true;
            deleted.acquisition = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_INCOMPLETE};
            delta->diis.push_back(deleted);
          }
        }
      }
      if (view.catalog_changed) {
        KirinoBroadcastSnapshot *catalog = nullptr;
        auto status = kirino_broadcast_snapshot(b, 0, &catalog);
        if (status != KIRINO_OK)
          return status;
        delta->catalog.reset(catalog);
        view.catalog = kirino_broadcast_snapshot_view(catalog);
      }
    }
    {
      std::lock_guard control(b->ingress_mutex);
      if (b->generation != view.next_cursor.request_revision ||
          b->load_publication()->loss_generation != b->loss_generation) {
        delta->modules.clear();
        delta->diis.clear();
        delta->dii_owners.clear();
        view.catalog = nullptr;
        delta->catalog.reset();
        view.resync_required = view.next_cursor.resynchronizing = true;
        view.gap.reasons |= b->generation != view.next_cursor.request_revision
                                ? KIRINO_BROADCAST_GAP_REQUEST_CHANGED
                                : KIRINO_BROADCAST_GAP_TRANSPORT;
      }
    }
    view.modules = delta->modules.data();
    view.module_count = delta->modules.size();
    view.diis = delta->diis.data();
    view.dii_count = delta->diis.size();
    *out = delta.release();
    return KIRINO_OK;
  });
}

void kirino_broadcast_delta_retain(KirinoBroadcastDelta *p) {
  if (p)
    ++p->references;
}

void kirino_broadcast_delta_release(KirinoBroadcastDelta *p) {
  if (p && --p->references == 0)
    delete p;
}

const KirinoBroadcastDeltaView *kirino_broadcast_delta_view(const KirinoBroadcastDelta *p) {
  return p ? &p->view : nullptr;
}

KirinoStatus kirino_broadcast_delta_reserve_copied_bytes(const KirinoBroadcastDelta *p,
                                                         size_t bytes,
                                                         KirinoInformationBytes **out) {
  return reserve_copy(p ? p->budget : nullptr, bytes, out);
}
}

extern "C" KirinoStatus
kirino_broadcast_snapshot_reserve_copied_bytes(const KirinoBroadcastSnapshot *p, size_t bytes,
                                               KirinoInformationBytes **out) {
  return reserve_copy(p ? p->budget : nullptr, bytes, out);
}

extern "C" const KirinoBroadcastSnapshot *
kirino_broadcast_delta_catalog(const KirinoBroadcastDelta *p) {
  return p ? p->catalog.get() : nullptr;
}

extern "C" KirinoStatus kirino_broadcast_work(KirinoBroadcast *b, KirinoBroadcastWork *out) {
  if (!b || !out)
    return KIRINO_INVALID_DATA;
  std::lock_guard serial(b->process_mutex);
  *out = {};
  out->counters = b->work_counters;
  out->retention = b->budget->usage();
  kirino_broadcast_query(b, &out->summary);
  out->module_count = b->carousel_modules;
  out->resource_count = b->published_resource_count;
  out->counters.ingress_copy_bytes = b->handoff_bytes.load();
  out->handoff_calls = b->handoff_calls.load();
  out->handoff_total_ns = b->handoff_total_ns.load();
  out->handoff_max_ns = b->handoff_max_ns.load();
  constexpr uint64_t bounds[] = {1000, 10000, 100000, 500000, 1000000, 2000000, 5000000};
  uint64_t seen = 0;
  out->handoff_p99_upper_ns = out->handoff_max_ns;
  for (size_t i = 0; i < 7; ++i) {
    seen += b->handoff_bins[i].load();
    if (seen >= (out->handoff_calls * 99 + 99) / 100) {
      out->handoff_p99_upper_ns = bounds[i];
      break;
    }
  }
  return KIRINO_OK;
}
