// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "catalog.hpp"
#include "raw_journal.hpp"
#include <atomic>
#include <deque>

namespace kirino::broadcast {
struct Ingress {
  TSSectionObservation section;
  KirinoServiceID service{};
  std::shared_ptr<const analysis::SectionData> receipt;
  std::unique_ptr<BroadcastLease> lease;
};

struct Publication {
  KirinoBroadcastSummary summary{};
  std::shared_ptr<const CatalogContent> catalog;
  std::shared_ptr<RawJournal> raw;
  uint64_t loss_generation = 0;
};
} // namespace kirino::broadcast

struct KirinoBroadcast {
  std::atomic<size_t> references{1};
  KirinoBroadcastLimits limits;
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  mutable std::mutex ingress_mutex;
  std::mutex process_mutex;
  KirinoAnalysis *attached = nullptr;
  kirino::broadcast::CatalogRequest request;
  KirinoObservationID observation{};
  uint64_t generation = 0, processed_generation = UINT64_MAX;
  std::deque<kirino::broadcast::Ingress> ingress, retired_ingress;
  size_t ingress_bytes = 0;
  bool pending_gap = false;
  uint32_t gap_reasons = 0;
  uint64_t loss_generation = 0, state_serial = 0, catalog_state_revision = 0;
  void gap_locked(uint32_t);
  void note_gap(uint32_t);
  KirinoBroadcastDiagnostics diagnostics{};
  std::shared_ptr<const kirino::broadcast::Publication> publication;

  std::shared_ptr<const kirino::broadcast::Publication> load_publication() const {
    return std::atomic_load(&publication);
  }

  void publish(std::shared_ptr<const kirino::broadcast::Publication> next) {
    std::atomic_store(&publication, std::move(next));
  }

  std::unique_ptr<kirino::broadcast::Catalog> catalog;
  std::shared_ptr<kirino::broadcast::RawJournal> raw;
  explicit KirinoBroadcast(KirinoBroadcastLimits);
  void configure(KirinoObservationID, kirino::broadcast::CatalogRequest);
  void reset(KirinoObservationID);
  void enqueue(const kirino::broadcast::TSSectionObservation &,
               std::shared_ptr<const kirino::analysis::SectionData>, KirinoServiceID);
  void process(size_t);
};

struct KirinoBroadcastSnapshot {
  std::atomic<size_t> references{1};
  KirinoBroadcastSnapshotView view{};
  std::shared_ptr<const kirino::broadcast::CatalogContent> content;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};
