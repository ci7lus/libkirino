// SPDX-License-Identifier: MPL-2.0
#include "collector.hpp"
#include "api/monotonic_id.hpp"
#include "event_journal.hpp"
#include "resource_access.hpp"
#include <algorithm>
#include <chrono>
using namespace kirino::broadcast;

namespace {
std::atomic<uint64_t> next_request_revision{1};

CarouselLimits carousel_limits(const KirinoBroadcastLimits &limits) {
  CarouselLimits out;
  out.max_modules = limits.max_modules;
  out.max_blocks_per_module = limits.max_blocks_per_module;
  out.max_inflight_blocks = limits.max_modules * limits.max_blocks_per_module;
  out.max_module_bytes = limits.max_wire_module_bytes;
  out.max_roster_metadata_bytes = limits.max_metadata_bytes;
  out.max_working_bytes = limits.max_retained_bytes;
  out.max_inflight_bytes = limits.max_retained_bytes;
  out.max_progress_missing_block_indices = limits.max_blocks_per_module;
  return out;
}

auto component_scope(const ComponentContext &c) {
  return std::tuple{c.observation.source.value,
                    c.observation.acquisition_epoch,
                    c.request_revision,
                    c.service.value,
                    c.pid,
                    c.component_id,
                    c.data_event_id,
                    c.carousel_id};
}
} // namespace

KirinoBroadcastModuleChange KirinoBroadcast::module_summary(const ModuleKey &key) const {
  KirinoBroadcastModuleChange result{};
  result.key = public_key(key);
  result.state = KIRINO_BROADCAST_ACCESS_STALE;
  auto found = carousels.find({key.service, key.component, key.pid});
  if (found == carousels.end() || found->second.state->module_key(key.module_id) != key) {
    result.deleted = true;
    return result;
  }
  const auto &entry = found->second;
  if (entry.state->module_list().dii_state != BMLDIIState::accepted ||
      !catalog->current_service(entry.context.service_id))
    return result;
  if (entry.state->conflicted(key.module_id)) {
    result.reasons = KIRINO_ACQUISITION_REASON_CONFLICT;
    return result;
  }
  result.state = KIRINO_BROADCAST_ACCESS_PENDING;
  auto record = entry.resources.find(key.module_id);
  if (record == entry.resources.end())
    return result;
  const auto &outcome = record->second->outcome;
  if (outcome.content) {
    result.state = KIRINO_BROADCAST_ACCESS_AVAILABLE;
    result.metadata_revision = outcome.content->metadata->revision;
    result.resource_count = outcome.content->metadata->resources.size();
  } else if (outcome.status == ResourceBuildStatus::capacity_exceeded) {
    result.state = KIRINO_BROADCAST_ACCESS_LIMITED;
    result.reasons = KIRINO_ACQUISITION_REASON_LIMIT;
  } else {
    result.state = KIRINO_BROADCAST_ACCESS_UNSUPPORTED;
    if (outcome.status == ResourceBuildStatus::malformed)
      result.reasons = KIRINO_ACQUISITION_REASON_INVALID;
  }
  return result;
}

void KirinoBroadcast::append_change(ModuleChangeRecord record) {
  try {
    if (next_change == UINT64_MAX)
      throw kirino::api::Error{KIRINO_LIMIT};
    if (!changes_lease) {
      auto lease = budget->reserve(limits.max_changes * sizeof(ModuleChangeRecord) + 64);
      lease->commit_metadata(limits.max_changes * sizeof(ModuleChangeRecord) + 64);
      changes.reserve(limits.max_changes);
      changes_lease = std::move(lease);
    }
    record.sequence = next_change++;
    if (changes.size() < limits.max_changes)
      changes.push_back(record);
    else {
      changes[change_head] = record;
      change_head = (change_head + 1) % changes.size();
    }
  } catch (const kirino::api::Error &error) {
    if (error.status != KIRINO_LIMIT)
      throw;
    ++change_loss;
  }
}

void KirinoBroadcast::record_change(const ModuleKey &key, bool deleted) {
  auto value = module_summary(key);
  if (deleted) {
    value.deleted = true;
    value.state = KIRINO_BROADCAST_ACCESS_STALE;
    value.metadata_revision = 0;
    value.resource_count = 0;
  }
  ModuleChangeRecord record;
  record.module = value;
  append_change(std::move(record));
}

void KirinoBroadcast::record_catalog_change() {
  ModuleChangeRecord record;
  record.catalog = true;
  append_change(std::move(record));
}

void KirinoBroadcast::record_dii_change(CarouselEntry &entry) {
  ModuleChangeRecord record;
  record.dii = DIIIdentity{entry.context.service, entry.context.service_id, entry.context.pid,
                           entry.context.component_id.value_or(0)};
  entry.dii_projection.reset();
  append_change(std::move(record));
}

std::shared_ptr<const DIIProjection> KirinoBroadcast::project_dii(CarouselEntry &entry) {
  if (entry.dii_projection)
    return entry.dii_projection;
  const auto &roster = entry.state->module_list();
  auto result = std::make_shared<DIIProjection>();
  const auto bytes =
      sizeof(DIIProjection) + 64 + roster.modules.size() * sizeof(KirinoBroadcastDIIModuleView);
  result->lease = budget->reserve(bytes);
  result->modules.reserve(roster.modules.size());
  auto &view = result->view;
  view.observation = entry.context.observation;
  view.request_revision = entry.context.request_revision;
  view.service = entry.context.service;
  view.service_id = entry.context.service_id;
  view.pid = entry.context.pid;
  view.component_tag = entry.context.component_id.value_or(0);
  view.content_revision = entry.dii_content_revision;
  view.has_dii = roster.has_dii;
  view.download_id = roster.download_id;
  view.transaction_id = roster.transaction_id;
  view.data_event_id = roster.data_event_id;
  view.block_size = roster.block_size;
  view.has_return_to_entry_flag = roster.return_to_entry_flag.has_value();
  view.return_to_entry_flag = roster.return_to_entry_flag.value_or(false);
  uint32_t reasons = entry.dii_fault_reasons;
  if (roster.dii_state == BMLDIIState::rejected)
    reasons |= KIRINO_ACQUISITION_REASON_INVALID;
  if (roster.dii_state == BMLDIIState::reset_after_gap ||
      !catalog->current_service(entry.context.service_id))
    reasons |= KIRINO_ACQUISITION_REASON_INCOMPLETE;
  view.acquisition = {reasons          ? KIRINO_ACQUISITION_STALE
                      : roster.has_dii ? KIRINO_ACQUISITION_AVAILABLE
                                       : KIRINO_ACQUISITION_UNOBSERVED,
                      reasons};
  for (const auto &info : roster.modules) {
    auto key = entry.state->module_key(info.module_id);
    if (!key)
      throw kirino::api::Error{KIRINO_INVALID_DATA};
    result->modules.push_back({public_key(*key), info.module_size});
  }
  view.modules = result->modules.data();
  view.module_count = result->modules.size();
  result->lease->commit_metadata(sizeof(DIIProjection) + 64 +
                                 result->modules.capacity() * sizeof(KirinoBroadcastDIIModuleView));
  kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copies,
                               result->modules.size());
  kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes, bytes);
  entry.dii_projection = result;
  return result;
}

void KirinoBroadcast::announce_roster(CarouselEntry &entry, bool state_changed) {
  try {
    const auto &roster = entry.state->module_list();
    auto lease = budget->reserve(roster.modules.size() * (sizeof(ModuleKey) + 96) + 64);
    std::map<uint16_t, ModuleKey> next;
    for (const auto &info : roster.modules)
      if (auto key = entry.state->module_key(info.module_id))
        next.emplace(info.module_id, *key);
    for (const auto &[id, key] : entry.announced) {
      auto found = next.find(id);
      if (found == next.end() || found->second != key)
        record_change(key, true);
    }
    for (const auto &[id, key] : next) {
      auto old = entry.announced.find(id);
      if (old == entry.announced.end() || old->second != key || state_changed ||
          roster.dii_state != BMLDIIState::accepted)
        record_change(key);
    }
    lease->commit_metadata(roster.modules.size() * (sizeof(ModuleKey) + 96) + 64);
    entry.announced = std::move(next);
    entry.announced_lease = std::move(lease);
  } catch (const kirino::api::Error &error) {
    if (error.status != KIRINO_LIMIT)
      throw;
    ++change_loss;
  }
}

void KirinoBroadcast::count_resources(CarouselEntry &entry, const PublishedModule &module,
                                      bool add) {
  size_t *slot = nullptr;
  switch (module.outcome.status) {
  case ResourceBuildStatus::available:
  case ResourceBuildStatus::opaque:
    slot = &entry.counts.ready;
    break;
  case ResourceBuildStatus::unsupported:
    slot = &entry.counts.unsupported;
    break;
  case ResourceBuildStatus::malformed:
    slot = &entry.counts.invalid;
    break;
  case ResourceBuildStatus::capacity_exceeded:
    slot = &entry.counts.limited;
    break;
  }
  const auto count = module.resource_count();
  if (add) {
    ++*slot;
    entry.counts.resources += count;
    published_resource_count += count;
  } else {
    --*slot;
    entry.counts.resources -= count;
    published_resource_count -= count;
  }
}

void KirinoBroadcast::prune_resources(CarouselEntry &entry, std::optional<uint16_t> id) {
  auto check = [&](auto it) {
    kirino::analysis::count_work(kirino::analysis::Work::module_visits);
    kirino::analysis::count_work(kirino::analysis::Work::resource_comparisons);
    auto current = entry.state->completed(it->first);
    if (!current || current->key != it->second->module->key) {
      count_resources(entry, *it->second, false);
      return entry.resources.erase(it);
    }
    return std::next(it);
  };
  if (id) {
    if (auto found = entry.resources.find(*id); found != entry.resources.end())
      check(found);
    return;
  }
  for (auto it = entry.resources.begin(); it != entry.resources.end();)
    it = check(it);
}

void KirinoBroadcast::build_module_resources(CarouselEntry &entry,
                                             std::shared_ptr<const CompletedModule> module) {
  auto found = entry.resources.find(module->key.module_id);
  if (found != entry.resources.end() && found->second->module->key == module->key &&
      found->second->outcome.content)
    return;
  auto result = std::make_shared<PublishedModule>();
  result->lease = budget->reserve(sizeof(PublishedModule) + sizeof(ModuleKey) + 160);
  result->module = std::move(module);
  auto effective = limits;
  auto old_count = found == entry.resources.end() ? 0 : found->second->resource_count();
  effective.max_module_resources = std::min(
      limits.max_module_resources, limits.max_resources - (published_resource_count - old_count));
  kirino::analysis::count_work(kirino::analysis::Work::module_visits);
  result->outcome = build_resources(result->module, *budget, effective);
  if (found != entry.resources.end())
    count_resources(entry, *found->second, false);
  auto [item, inserted] = entry.resources.insert_or_assign(result->module->key.module_id, result);
  (void)inserted;
  count_resources(entry, *item->second, true);
  if (result->outcome.content)
    ++broadcast_content_revision;
  record_change(result->module->key);
}

KirinoAcquisitionItem KirinoBroadcast::resource_state() const {
  if (!catalog)
    return {};
  if (carousel_catalog != catalog->content)
    return {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  if (!catalog->current_components())
    return {carousels.empty() ? KIRINO_ACQUISITION_UNOBSERVED : KIRINO_ACQUISITION_STALE,
            KIRINO_ACQUISITION_REASON_INCOMPLETE};
  if (carousels.empty())
    return {catalog->content->component_count == 0 ? KIRINO_ACQUISITION_ABSENT
                                                   : KIRINO_ACQUISITION_UNSUPPORTED,
            0};
  bool complete = true, observed = false, unsupported = false;
  uint32_t reasons = 0;
  for (const auto &[key, entry] : carousels) {
    (void)key;
    const auto &roster = entry.state->module_list();
    observed |= roster.has_dii;
    complete &= roster.has_dii && roster.dii_state == BMLDIIState::accepted && !roster.gap &&
                entry.counts.ready == roster.modules.size();
    reasons |= entry.wire_fault_reasons;
    if (entry.counts.limited || entry.state->completed_count() > entry.resources.size())
      reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
    if (entry.counts.invalid)
      reasons |= KIRINO_ACQUISITION_REASON_INVALID;
    if (roster.dii_state == BMLDIIState::rejected)
      reasons |= KIRINO_ACQUISITION_REASON_INVALID;
    unsupported |= entry.counts.unsupported != 0;
  }
  if (reasons)
    return {KIRINO_ACQUISITION_STALE, reasons};
  if (unsupported)
    return {KIRINO_ACQUISITION_UNSUPPORTED, 0};
  if (complete)
    return {published_resource_count ? KIRINO_ACQUISITION_AVAILABLE : KIRINO_ACQUISITION_ABSENT, 0};
  return {observed ? KIRINO_ACQUISITION_PARTIAL : KIRINO_ACQUISITION_UNOBSERVED,
          observed ? KIRINO_ACQUISITION_REASON_INCOMPLETE : 0u};
}

void KirinoBroadcast::refresh_carousels(KirinoObservationID id, uint64_t revision) {
  if (carousel_catalog == catalog->content)
    return;
  auto staging = budget->reserve(catalog->content->pids.size() * (sizeof(ComponentContext) + 160));
  std::map<CarouselKey, ComponentContext> desired;
  for (const auto &[service_id, service] : catalog->content->service_index) {
    for (const auto &component : service->components) {
      if (!component.has_component_tag || !component.bxml.has_carousel_info ||
          component.bxml.transmission_format != 0)
        continue;
      ComponentContext context;
      context.observation = id;
      context.request_revision = revision;
      context.service = component.service;
      context.service_id = service_id;
      context.pid = component.pid;
      context.component_id = component.component_tag;
      if (component.bxml.present)
        context.data_event_id = component.bxml.data_event_id;
      desired.emplace(CarouselKey{component.service.value, component.component_tag, component.pid},
                      context);
    }
  }
  for (auto it = carousels.begin(); it != carousels.end();) {
    auto next = desired.find(it->first);
    if (next == desired.end() ||
        component_scope(next->second) != component_scope(it->second.context)) {
      record_dii_change(it->second);
      for (const auto &[id, key] : it->second.announced) {
        (void)id;
        record_change(key, true);
      }
      carousel_modules -= it->second.state->module_list().modules.size();
      published_resource_count -= it->second.counts.resources;
      it = carousels.erase(it);
    } else
      ++it;
  }
  for (const auto &[key, context] : desired) {
    if (carousels.contains(key))
      continue;
    CarouselEntry entry;
    entry.lease = budget->reserve(sizeof(CarouselEntry) + sizeof(Carousel) + 256);
    entry.context = context;
    entry.dii_content_revision = ++broadcast_content_revision;
    entry.state = std::make_unique<Carousel>(budget, carousel_limits(limits));
    entry.lease->commit_metadata(sizeof(CarouselEntry) + sizeof(Carousel) + 256);
    auto inserted = carousels.emplace(key, std::move(entry));
    record_dii_change(inserted.first->second);
  }
  carousel_routes.clear();
  for (auto &[key, entry] : carousels) {
    (void)key;
    carousel_routes[entry.context.pid].push_back(&entry);
  }
  if (events) {
    std::array<ComponentContext, 64> contexts;
    size_t count = 0;
    for (const auto &[key, entry] : carousels) {
      (void)key;
      contexts[count++] = entry.context;
    }
    events->retain_components(std::span(contexts).first(count));
  }
  carousel_catalog = catalog->content;
}

bool KirinoBroadcast::process_carousel(Ingress &item, KirinoBroadcastStamp stamp,
                                       KirinoBroadcastDiagnostics &delta) {
  if (item.section.bytes.empty())
    return false;
  auto table = std::to_integer<uint8_t>(item.section.bytes[0]);
  if (table != 0x3b && table != 0x3c)
    return false;
  auto route = carousel_routes.find(item.section.pid);
  if (route == carousel_routes.end())
    return false;
  bool state_changed = false, attempted = false;
  for (auto entry : route->second) {
    if (!catalog->current_service(entry->context.service_id))
      continue;
    attempted = true;
    auto context = entry->context;
    context.source_offset = item.section.source_offset;
    context.completion_source_offset = item.section.completion_source_offset;
    context.continuity_gap = item.section.gap_before;
    auto &state = *entry->state;
    const auto old_count = state.module_list().modules.size();
    state.set_module_limit(limits.max_modules - (carousel_modules - old_count));
    auto change = state.ingest(item.section.bytes, context, stamp);
    carousel_modules = carousel_modules - old_count + state.module_list().modules.size();
    if (change.content_changed)
      ++broadcast_content_revision;
    if (change.progress_changed)
      ++broadcast_progress_revision;
    if (table == 0x3b) {
      auto previous = entry->dii_fault_reasons;
      if (change.status == CarouselStatus::capacity_exceeded)
        entry->dii_fault_reasons = KIRINO_ACQUISITION_REASON_LIMIT;
      else if (change.status == CarouselStatus::malformed ||
               change.status == CarouselStatus::crc_mismatch ||
               change.status == CarouselStatus::conflict)
        entry->dii_fault_reasons = KIRINO_ACQUISITION_REASON_INVALID;
      else if (change.status == CarouselStatus::accepted ||
               change.status == CarouselStatus::duplicate ||
               (change.status == CarouselStatus::incomplete &&
                state.module_list().dii_state == BMLDIIState::accepted))
        entry->dii_fault_reasons = 0;
      if (change.content_changed)
        entry->dii_content_revision = broadcast_content_revision;
      if (change.content_changed || change.state_changed || previous != entry->dii_fault_reasons) {
        record_dii_change(*entry);
        state_changed = true;
      }
    }
    if (table == 0x3b && state.module_list().dii_state == BMLDIIState::accepted)
      entry->wire_fault_reasons = state.reason() == CarouselDiagnosticReason::block_conflict
                                      ? KIRINO_ACQUISITION_REASON_CONFLICT
                                      : 0;
    if (change.status == CarouselStatus::capacity_exceeded)
      entry->wire_fault_reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
    if (table == 0x3b && (change.status == CarouselStatus::malformed ||
                          change.status == CarouselStatus::crc_mismatch ||
                          change.status == CarouselStatus::conflict))
      entry->wire_fault_reasons |= KIRINO_ACQUISITION_REASON_INVALID;
    if (change.content_changed) {
      if (table == 0x3b) {
        for (auto id : change.changed_modules)
          prune_resources(*entry, id);
      } else
        prune_resources(*entry, change.module_id);
    }
    if (table == 0x3b && (change.content_changed || change.state_changed))
      announce_roster(*entry, change.state_changed);
    if (change.completed)
      build_module_resources(*entry, change.completed);
    else if (table == 0x3c &&
             (change.content_changed ||
              (change.status == CarouselStatus::conflict && change.progress_changed)))
      if (auto key = state.module_key(change.module_id))
        record_change(*key);
    state_changed |= change.state_changed;
    if (change.status == CarouselStatus::accepted || change.status == CarouselStatus::incomplete ||
        change.status == CarouselStatus::complete || change.status == CarouselStatus::duplicate)
      item.accepted = true;
    if (change.status == CarouselStatus::duplicate)
      ++delta.duplicate_sections;
    if (change.status == CarouselStatus::conflict || change.status == CarouselStatus::malformed ||
        change.status == CarouselStatus::crc_mismatch)
      ++delta.invalid_sections;
    if (change.status == CarouselStatus::capacity_exceeded)
      ++delta.ingress_dropped;
  }
  if (attempted)
    ++delta.carousel_sections;
  return state_changed;
}

KirinoAcquisitionItem KirinoBroadcast::event_state() const {
  if (!events || !catalog)
    return {};
  if (carousel_catalog != catalog->content)
    return {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  if (!catalog->current_components())
    return {carousels.empty() ? KIRINO_ACQUISITION_UNOBSERVED : KIRINO_ACQUISITION_STALE,
            KIRINO_ACQUISITION_REASON_INCOMPLETE};
  if (carousels.empty())
    return {catalog->content->component_count == 0 ? KIRINO_ACQUISITION_ABSENT
                                                   : KIRINO_ACQUISITION_UNSUPPORTED,
            0};
  return events->coverage(carousels.size());
}

bool KirinoBroadcast::process_event(Ingress &item, KirinoBroadcastStamp stamp,
                                    KirinoBroadcastDiagnostics &delta) {
  if (item.section.bytes.empty() || item.section.bytes[0] != std::byte{0x3d})
    return false;
  auto route = carousel_routes.find(item.section.pid);
  if (route == carousel_routes.end())
    return false;
  bool changed = false;
  for (auto entry : route->second) {
    if (!catalog->current_service(entry->context.service_id))
      continue;
    auto context = entry->context;
    context.source_offset = item.section.source_offset;
    context.completion_source_offset = item.section.completion_source_offset;
    auto sequence = events->sequence(), loss = events->loss_revision();
    auto quality = events->coverage(carousels.size());
    CarouselStatus status;
    try {
      status = events->accept(item.section.bytes, context, stamp);
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_LIMIT)
        throw;
      events->note_loss(KIRINO_BROADCAST_GAP_OVERFLOW);
      status = CarouselStatus::capacity_exceeded;
    }
    if (status == CarouselStatus::accepted || status == CarouselStatus::duplicate)
      item.accepted = true;
    if (status == CarouselStatus::duplicate)
      ++delta.duplicate_sections;
    if (status == CarouselStatus::malformed || status == CarouselStatus::conflict ||
        status == CarouselStatus::crc_mismatch)
      ++delta.invalid_sections;
    if (status == CarouselStatus::capacity_exceeded)
      ++delta.ingress_dropped;
    auto next = events->coverage(carousels.size());
    changed |= sequence != events->sequence() || loss != events->loss_revision() ||
               next.state != quality.state || next.reasons != quality.reasons;
  }
  ++delta.carousel_sections;
  return changed;
}

KirinoBroadcast::KirinoBroadcast(KirinoBroadcastLimits l)
    : limits(l), budget(std::make_shared<BroadcastBudget>(l.max_retained_bytes, l.max_handles,
                                                          l.max_metadata_bytes, l.max_reservations,
                                                          l.max_waiters, l.max_copied_bytes)) {
  publish(std::make_shared<Publication>());
}

void KirinoBroadcast::configure(KirinoObservationID id, CatalogRequest next) {
  std::deque<Ingress> retired, previous_retired;
  auto root = std::make_shared<Publication>();
  {
    std::lock_guard lock(ingress_mutex);
    if (!kirino::api::allocate_monotonic(next_request_revision, generation))
      throw kirino::api::Error{KIRINO_LIMIT};
    observation = id;
    request = std::move(next);
    invalidate_waiters(request.mask & KIRINO_BROADCAST_RESOURCES
                           ? KIRINO_BROADCAST_ACCESS_STALE
                           : KIRINO_BROADCAST_ACCESS_DISABLED);
    retired.swap(ingress);
    previous_retired.swap(retired_ingress);
    ingress_bytes = 0;
    pending_gap = false;
    gap_reasons = 0;
    loss_generation = state_serial = catalog_state_revision = 0;
    root->summary.stamp.observation = id;
    root->summary.stamp.request_revision = generation;
    root->summary.requested_mask = request.mask;
    publish(root);
  }
}

void KirinoBroadcast::reset(KirinoObservationID id) {
  CatalogRequest copy;
  {
    std::lock_guard lock(ingress_mutex);
    copy = request;
  }
  configure(id, std::move(copy));
}

void KirinoBroadcast::gap_locked(uint32_t reason) {
  if (!request.mask)
    return;
  invalidate_waiters(KIRINO_BROADCAST_ACCESS_STALE);
  pending_gap = true;
  gap_reasons |= reason;
  ++loss_generation;
  ++state_serial;
  if (retired_ingress.empty())
    retired_ingress.swap(ingress);
  ingress_bytes = 0;
}

void KirinoBroadcast::note_gap(uint32_t reason) {
  std::lock_guard lock(ingress_mutex);
  gap_locked(reason);
}

void KirinoBroadcast::enqueue(const TSSectionObservation &section,
                              std::shared_ptr<const kirino::analysis::SectionData> receipt,
                              KirinoServiceID service) {
  struct Measure {
    KirinoBroadcast &owner;
    std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();

    ~Measure() {
      auto nanos = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - begin)
                                .count());
      constexpr uint64_t bounds[] = {1000, 10000, 100000, 500000, 1000000, 2000000, 5000000};
      size_t bin = 0;
      while (bin < 7 && nanos > bounds[bin])
        ++bin;
      owner.handoff_bins[bin].fetch_add(1, std::memory_order_relaxed);
      owner.handoff_calls.fetch_add(1, std::memory_order_relaxed);
      owner.handoff_total_ns.fetch_add(nanos, std::memory_order_relaxed);
      auto maximum = owner.handoff_max_ns.load(std::memory_order_relaxed);
      while (maximum < nanos && !owner.handoff_max_ns.compare_exchange_weak(
                                    maximum, nanos, std::memory_order_relaxed)) {
      }
    }
  } measured{*this};

  std::lock_guard lock(ingress_mutex);
  if (!request.mask)
    return;
  if (section.bytes.empty())
    return;
  auto table = std::to_integer<uint8_t>(section.bytes[0]);
  bool catalog_section = table == 0 || table == 2 || table == 0x42 || table == 0xc4;
  bool wants_catalog = request.mask & (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES |
                                       KIRINO_BROADCAST_EVENTS);
  bool raw_section =
      (request.mask & KIRINO_BROADCAST_RAW) &&
      (request.raw_pids.empty() ||
       std::binary_search(request.raw_pids.begin(), request.raw_pids.end(), section.pid));
  bool carousel_section =
      ((request.mask & KIRINO_BROADCAST_RESOURCES) && (table == 0x3b || table == 0x3c)) ||
      ((request.mask & KIRINO_BROADCAST_EVENTS) && table == 0x3d);
  if (!(wants_catalog && catalog_section) && !raw_section && !carousel_section)
    return;
  if (section.gap_before)
    gap_locked(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  auto drop = [&](int kind) {
    if (kind == 0)
      ++diagnostics.ingress_retired_drops;
    else if (kind == 1)
      ++diagnostics.ingress_capacity_drops;
    else
      ++diagnostics.ingress_budget_drops;
    diagnostics.last_drop_epoch = observation.acquisition_epoch;
    diagnostics.last_drop_offset = section.source_offset;
    ++diagnostics.ingress_dropped;
    ++diagnostics.revision;
    gap_locked(KIRINO_ACQUISITION_REASON_LIMIT);
  };
  if (!retired_ingress.empty()) {
    drop(0);
    return;
  }
  if (ingress.size() >= limits.max_ingress_sections ||
      section.bytes.size() > limits.max_ingress_bytes - ingress_bytes) {
    drop(1);
    return;
  }
  try {
    Ingress item;
    item.lease = budget->reserve(sizeof(Ingress) + section.bytes.size(), nullptr, false,
                                 LeaseKind::storage, LeaseCategory::ingress);
    item.section = section;
    handoff_bytes.fetch_add(section.bytes.size(), std::memory_order_relaxed);
    kirino::analysis::count_work(kirino::analysis::Work::ingress_copy_bytes, section.bytes.size());
    item.service = service;
    item.receipt = std::move(receipt);
    ingress.push_back(std::move(item));
    ingress_bytes += section.bytes.size();
  } catch (const kirino::api::Error &error) {
    if (error.status != KIRINO_LIMIT)
      throw;
    drop(2);
  } catch (const std::bad_alloc &) {
    drop(2);
  }
}

void KirinoBroadcast::process(size_t max_sections) {
  std::lock_guard writer(process_mutex);
  BroadcastWorkScope measured{work_counters};
  std::deque<Ingress> work, retired;
  CatalogRequest current;
  KirinoObservationID id;
  uint64_t token, loss_token;
  uint32_t reasons;
  bool gap;
  {
    std::lock_guard lock(ingress_mutex);
    current = request;
    id = observation;
    token = generation;
    loss_token = loss_generation;
    reasons = gap_reasons;
    retired.swap(retired_ingress);
    gap = std::exchange(pending_gap, false);
    auto count = std::min({max_sections ? max_sections : limits.max_process_sections,
                           limits.max_process_sections, ingress.size()});
    for (size_t i = 0; i < count; ++i) {
      ingress_bytes -= ingress.front().section.bytes.size();
      work.push_back(std::move(ingress.front()));
      ingress.pop_front();
    }
  }
  if (work.empty() && !gap && processed_generation == token)
    return;
  if (processed_generation != token) {
    catalog.reset();
    raw.reset();
    events.reset();
    carousels.clear();
    changes.clear();
    change_head = 0;
    next_change = 1;
    change_loss = 0;
    carousel_routes.clear();
    carousel_catalog.reset();
    carousel_modules = published_resource_count = 0;
    broadcast_content_revision = broadcast_progress_revision = processed_catalog_revision = 0;
    catalog = std::make_unique<Catalog>(budget, limits, current);
    raw = (current.mask & KIRINO_BROADCAST_RAW)
              ? std::make_shared<RawJournal>(budget, limits, id, token)
              : nullptr;
    events = (current.mask & KIRINO_BROADCAST_EVENTS)
                 ? std::make_shared<EventJournal>(budget, limits, id, token)
                 : nullptr;
    processed_generation = token;
  }
  if (gap) {
    ++change_loss;
    if (events)
      events->gap(KIRINO_BROADCAST_GAP_TRANSPORT);
    bool withdrawn = false;
    for (auto &[key, entry] : carousels) {
      withdrawn |= entry.state->module_list().has_dii;
      (void)key;
      entry.state->gap();
      entry.announced.clear();
      entry.announced_lease.reset();
      entry.resources.clear();
      entry.counts = {};
      entry.wire_fault_reasons = reasons | KIRINO_ACQUISITION_REASON_INCOMPLETE;
      entry.dii_fault_reasons = KIRINO_ACQUISITION_REASON_INCOMPLETE;
      entry.dii_projection.reset();
    }
    carousel_modules = published_resource_count = 0;
    if (!carousels.empty()) {
      if (withdrawn)
        ++broadcast_content_revision;
      ++broadcast_progress_revision;
    }
    if (current.mask &
        (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS))
      catalog->gap(reasons);
    if (raw)
      raw->note_loss((reasons & KIRINO_ACQUISITION_REASON_LIMIT) ? RawLoss::capacity
                                                                 : RawLoss::transport);
  }
  KirinoBroadcastDiagnostics delta{};
  for (auto &item : work) {
    try {
      if (current.mask &
          (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS)) {
        auto status = catalog->accept(item.section, std::move(item.receipt), item.service);
        item.accepted = status == TSSectionStatus::accepted ||
                        status == TSSectionStatus::incomplete ||
                        status == TSSectionStatus::duplicate;
        if (status == TSSectionStatus::duplicate)
          ++delta.duplicate_sections;
        else if (status == TSSectionStatus::malformed || status == TSSectionStatus::conflict)
          ++delta.invalid_sections;
      }
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_LIMIT)
        throw;
      if (current.mask &
          (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS))
        catalog->gap();
      if (raw)
        raw->note_loss(RawLoss::capacity);
      ++delta.ingress_dropped;
    }
  }
  try {
    catalog->publish();
  } catch (const kirino::api::Error &error) {
    if (error.status != KIRINO_LIMIT)
      throw;
    catalog->gap();
    ++delta.ingress_dropped;
  }
  if (processed_catalog_revision != catalog->revision) {
    ++broadcast_content_revision;
    processed_catalog_revision = catalog->revision;
    record_catalog_change();
  }
  bool carousel_state_changed = false;
  if (current.mask & (KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS)) {
    try {
      refresh_carousels(id, token);
      if (catalog_state_revision != catalog->state_revision) {
        record_catalog_change();
        for (auto &[scope, entry] : carousels) {
          (void)scope;
          bool current = catalog->current_service(entry.context.service_id);
          if (entry.current == current)
            continue;
          entry.current = current;
          record_dii_change(entry);
          for (const auto &[module, key] : entry.announced) {
            (void)module;
            record_change(key);
          }
        }
      }
      for (auto &item : work) {
        auto stamp = KirinoBroadcastStamp{id, broadcast_content_revision, state_serial, token};
        if (current.mask & KIRINO_BROADCAST_RESOURCES)
          carousel_state_changed |= process_carousel(item, stamp, delta);
        if (events)
          carousel_state_changed |= process_event(item, stamp, delta);
      }
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_LIMIT)
        throw;
      carousel_state_changed = true;
      ++delta.ingress_dropped;
    }
  }
  for (auto &item : work) {
    if (raw &&
        (current.raw_pids.empty() ||
         std::binary_search(current.raw_pids.begin(), current.raw_pids.end(), item.section.pid))) {
      try {
        item.accepted |= raw->append(std::move(item.section));
      } catch (const kirino::api::Error &error) {
        if (error.status != KIRINO_LIMIT)
          throw;
        raw->note_loss(RawLoss::capacity);
        ++delta.ingress_dropped;
      }
    }
    if (item.accepted)
      ++delta.accepted_sections;
  }
  auto root = std::make_shared<Publication>();
  root->catalog = catalog->content;
  root->catalog_revision = catalog->revision;
  root->raw = raw;
  root->summary.stamp = {id, broadcast_content_revision, catalog->state_revision, token};
  root->summary.progress_revision = broadcast_progress_revision;
  if (current.mask & KIRINO_BROADCAST_RESOURCES)
    root->summary.resources = resource_state();
  if (root->summary.resources.state == KIRINO_ACQUISITION_AVAILABLE ||
      root->summary.resources.state == KIRINO_ACQUISITION_ABSENT)
    root->summary.observed_mask |= KIRINO_BROADCAST_RESOURCES;
  if (events) {
    root->summary.events = event_state();
    root->summary.event_sequence = events->sequence();
    root->summary.event_loss_revision = events->loss_revision();
    root->summary.event_loss_reasons = events->loss_reasons();
    if (root->summary.events.state == KIRINO_ACQUISITION_AVAILABLE ||
        root->summary.events.state == KIRINO_ACQUISITION_ABSENT)
      root->summary.observed_mask |= KIRINO_BROADCAST_EVENTS;
  }
  root->summary.requested_mask = current.mask;
  root->summary.catalog = catalog->state;
  if (raw) {
    auto stats = raw->stats();
    root->summary.raw_sequence = stats.sequence;
    root->summary.raw_diagnostic_revision = stats.loss_revision;
    root->summary.raw_loss_reasons = stats.losses;
    root->summary.raw.state = stats.losses ? KIRINO_ACQUISITION_PARTIAL
                                           : (stats.sequence ? KIRINO_ACQUISITION_AVAILABLE
                                                             : KIRINO_ACQUISITION_UNOBSERVED);
    if (stats.losses & KIRINO_BROADCAST_GAP_OVERFLOW)
      root->summary.raw.reasons |= KIRINO_ACQUISITION_REASON_LIMIT;
    if (stats.sequence)
      root->summary.observed_mask |= KIRINO_BROADCAST_RAW;
  }
  if (catalog->state.state == KIRINO_ACQUISITION_AVAILABLE ||
      catalog->state.state == KIRINO_ACQUISITION_ABSENT)
    root->summary.observed_mask |= KIRINO_BROADCAST_CATALOG;
  std::lock_guard lock(ingress_mutex);
  diagnostics.carousel_sections += delta.carousel_sections;
  diagnostics.accepted_sections += delta.accepted_sections;
  diagnostics.invalid_sections += delta.invalid_sections;
  diagnostics.duplicate_sections += delta.duplicate_sections;
  diagnostics.ingress_dropped += delta.ingress_dropped;
  if (!work.empty() || gap)
    ++diagnostics.revision;
  if (generation != token || loss_generation != loss_token)
    return;
  revalidate_waiters();
  auto old = load_publication();
  auto acquisition_changed = [](KirinoAcquisitionItem a, KirinoAcquisitionItem b) {
    return a.state != b.state || a.reasons != b.reasons;
  };
  bool state_changed = acquisition_changed(root->summary.resources, old->summary.resources) ||
                       acquisition_changed(root->summary.raw, old->summary.raw) ||
                       acquisition_changed(root->summary.events, old->summary.events) ||
                       carousel_state_changed || catalog_state_revision != catalog->state_revision;
  if (state_changed) {
    ++state_serial;
    catalog_state_revision = catalog->state_revision;
  }
  root->summary.stamp.state_revision = state_serial;
  root->loss_generation = loss_token;
  root->summary.publication_sequence = old->summary.publication_sequence;
  if (old->summary.stamp.content_revision != broadcast_content_revision || state_changed ||
      root->summary.event_sequence != old->summary.event_sequence ||
      root->summary.event_loss_revision != old->summary.event_loss_revision ||
      old->summary.progress_revision != broadcast_progress_revision)
    ++root->summary.publication_sequence;
  root->summary.diagnostic_revision = diagnostics.revision;
  root->summary.ingress_gaps = diagnostics.ingress_dropped;
  if (root->summary.catalog.state == KIRINO_ACQUISITION_AVAILABLE ||
      root->summary.catalog.state == KIRINO_ACQUISITION_ABSENT)
    gap_reasons = 0;
  publish(std::move(root));
}
