// SPDX-License-Identifier: MPL-2.0
#include "collector.hpp"
#include <algorithm>
using namespace kirino::broadcast;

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
    if (generation == UINT64_MAX)
      throw kirino::api::Error{KIRINO_LIMIT};
    ++generation;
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
  if (!(wants_catalog && catalog_section) && !raw_section)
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
    catalog = std::make_unique<Catalog>(budget, limits, current);
    raw = (current.mask & KIRINO_BROADCAST_RAW)
              ? std::make_shared<RawJournal>(budget, limits, id, token)
              : nullptr;
    processed_generation = token;
  }
  if (gap) {
    if (current.mask & KIRINO_BROADCAST_CATALOG)
      catalog->gap(reasons);
    if (raw)
      raw->note_loss((reasons & KIRINO_ACQUISITION_REASON_LIMIT) ? RawLoss::capacity
                                                                 : RawLoss::transport);
  }
  KirinoBroadcastDiagnostics delta{};
  for (auto &item : work) {
    try {
      bool accepted = false;
      if (current.mask &
          (KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS)) {
        auto status = catalog->accept(item.section, std::move(item.receipt), item.service);
        accepted = status == TSSectionStatus::accepted || status == TSSectionStatus::incomplete ||
                   status == TSSectionStatus::duplicate;
        if (status == TSSectionStatus::duplicate)
          ++delta.duplicate_sections;
        else if (status == TSSectionStatus::malformed || status == TSSectionStatus::conflict)
          ++delta.invalid_sections;
      }
      if (raw &&
          (current.raw_pids.empty() ||
           std::binary_search(current.raw_pids.begin(), current.raw_pids.end(), item.section.pid)))
        accepted |= raw->append(std::move(item.section));
      if (accepted)
        ++delta.accepted_sections;
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_LIMIT)
        throw;
      if (current.mask & KIRINO_BROADCAST_CATALOG)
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
  auto root = std::make_shared<Publication>();
  root->catalog = catalog->content;
  root->raw = raw;
  root->summary.stamp = {id, catalog->revision, catalog->state_revision, token};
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
  diagnostics.accepted_sections += delta.accepted_sections;
  diagnostics.invalid_sections += delta.invalid_sections;
  diagnostics.duplicate_sections += delta.duplicate_sections;
  diagnostics.ingress_dropped += delta.ingress_dropped;
  if (!work.empty() || gap)
    ++diagnostics.revision;
  if (generation != token || loss_generation != loss_token)
    return;
  bool state_changed = catalog_state_revision != catalog->state_revision;
  if (state_changed) {
    ++state_serial;
    catalog_state_revision = catalog->state_revision;
  }
  root->summary.stamp.state_revision = state_serial;
  root->loss_generation = loss_token;
  auto old = load_publication();
  root->summary.publication_sequence = old->summary.publication_sequence;
  if (old->summary.stamp.content_revision != catalog->revision || state_changed)
    ++root->summary.publication_sequence;
  root->summary.diagnostic_revision = diagnostics.revision;
  root->summary.ingress_gaps = diagnostics.ingress_dropped;
  if (root->summary.catalog.state == KIRINO_ACQUISITION_AVAILABLE ||
      root->summary.catalog.state == KIRINO_ACQUISITION_ABSENT)
    gap_reasons = 0;
  publish(std::move(root));
}
