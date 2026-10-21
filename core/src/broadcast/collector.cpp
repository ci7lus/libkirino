// SPDX-License-Identifier: MPL-2.0
#include "collector.hpp"
#include "api/monotonic_id.hpp"
#include <algorithm>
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
      carousel_modules -= it->second.state->module_list().modules.size();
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
    entry.state = std::make_unique<Carousel>(budget, carousel_limits(limits));
    entry.lease->commit_metadata(sizeof(CarouselEntry) + sizeof(Carousel) + 256);
    carousels.emplace(key, std::move(entry));
  }
  carousel_routes.clear();
  for (auto &[key, entry] : carousels) {
    (void)key;
    carousel_routes[entry.context.pid].push_back(&entry);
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
    state_changed |= change.state_changed;
    if (change.status == CarouselStatus::accepted || change.status == CarouselStatus::incomplete ||
        change.status == CarouselStatus::complete || change.status == CarouselStatus::duplicate)
      item.accepted = true;
    if (change.status == CarouselStatus::duplicate)
      ++delta.duplicate_sections;
    if (change.status == CarouselStatus::conflict || change.status == CarouselStatus::malformed ||
        change.status == CarouselStatus::crc_mismatch)
      ++delta.invalid_sections;
    if (change.status == CarouselStatus::capacity_exceeded) {
      broadcast_resource_state = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
      ++delta.ingress_dropped;
    } else if (state.module_list().has_dii) {
      broadcast_resource_state = {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE};
    }
  }
  if (attempted)
    ++delta.carousel_sections;
  return state_changed;
}

KirinoBroadcast::KirinoBroadcast(KirinoBroadcastLimits l)
    : limits(l), budget(std::make_shared<BroadcastBudget>(l.max_retained_bytes, l.max_handles,
                                                          l.max_metadata_bytes)) {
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
      (request.mask & KIRINO_BROADCAST_RESOURCES) && (table == 0x3b || table == 0x3c);
  if (!(wants_catalog && catalog_section) && !raw_section && !carousel_section)
    return;
  if (section.gap_before)
    gap_locked(KIRINO_ACQUISITION_REASON_INCOMPLETE);
  auto drop = [&] {
    ++diagnostics.ingress_dropped;
    ++diagnostics.revision;
    gap_locked(KIRINO_ACQUISITION_REASON_LIMIT);
  };
  if (!retired_ingress.empty() || ingress.size() >= limits.max_ingress_sections ||
      section.bytes.size() > limits.max_ingress_bytes - ingress_bytes) {
    drop();
    return;
  }
  try {
    Ingress item;
    item.lease = budget->reserve(sizeof(Ingress) + section.bytes.size());
    item.section = section;
    item.service = service;
    item.receipt = std::move(receipt);
    ingress.push_back(std::move(item));
    ingress_bytes += section.bytes.size();
  } catch (const kirino::api::Error &error) {
    if (error.status != KIRINO_LIMIT)
      throw;
    drop();
  } catch (const std::bad_alloc &) {
    drop();
  }
}

void KirinoBroadcast::process(size_t max_sections) {
  std::lock_guard writer(process_mutex);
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
    carousels.clear();
    carousel_routes.clear();
    carousel_catalog.reset();
    carousel_modules = 0;
    broadcast_content_revision = broadcast_progress_revision = processed_catalog_revision = 0;
    broadcast_resource_state = {};
    catalog = std::make_unique<Catalog>(budget, limits, current);
    raw = (current.mask & KIRINO_BROADCAST_RAW)
              ? std::make_shared<RawJournal>(budget, limits, id, token)
              : nullptr;
    processed_generation = token;
  }
  if (gap) {
    bool withdrawn = false;
    for (auto &[key, entry] : carousels) {
      withdrawn |= entry.state->module_list().has_dii;
      (void)key;
      entry.state->gap();
    }
    carousel_modules = 0;
    if (!carousels.empty()) {
      if (withdrawn)
        ++broadcast_content_revision;
      ++broadcast_progress_revision;
      broadcast_resource_state = {KIRINO_ACQUISITION_STALE,
                                  reasons | KIRINO_ACQUISITION_REASON_INCOMPLETE};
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
  }
  bool carousel_state_changed = false;
  if (current.mask & KIRINO_BROADCAST_RESOURCES) {
    try {
      refresh_carousels(id, token);
      for (auto &item : work)
        carousel_state_changed |=
            process_carousel(item, {id, broadcast_content_revision, state_serial, token}, delta);
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_LIMIT)
        throw;
      broadcast_resource_state = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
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
  root->raw = raw;
  root->summary.stamp = {id, broadcast_content_revision, catalog->state_revision, token};
  root->summary.progress_revision = broadcast_progress_revision;
  root->summary.resources = broadcast_resource_state;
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
  auto old = load_publication();
  auto acquisition_changed = [](KirinoAcquisitionItem a, KirinoAcquisitionItem b) {
    return a.state != b.state || a.reasons != b.reasons;
  };
  bool state_changed = acquisition_changed(root->summary.resources, old->summary.resources) ||
                       acquisition_changed(root->summary.raw, old->summary.raw) ||
                       carousel_state_changed || catalog_state_revision != catalog->state_revision;
  if (state_changed) {
    ++state_serial;
    catalog_state_revision = catalog->state_revision;
  }
  root->summary.stamp.state_revision = state_serial;
  root->loss_generation = loss_token;
  root->summary.publication_sequence = old->summary.publication_sequence;
  if (old->summary.stamp.content_revision != broadcast_content_revision || state_changed ||
      old->summary.progress_revision != broadcast_progress_revision)
    ++root->summary.publication_sequence;
  root->summary.diagnostic_revision = diagnostics.revision;
  root->summary.ingress_gaps = diagnostics.ingress_dropped;
  if (root->summary.catalog.state == KIRINO_ACQUISITION_AVAILABLE ||
      root->summary.catalog.state == KIRINO_ACQUISITION_ABSENT)
    gap_reasons = 0;
  publish(std::move(root));
}
