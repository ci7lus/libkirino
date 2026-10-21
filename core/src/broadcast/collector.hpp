// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "carousel.hpp"
#include "catalog.hpp"
#include "module_resources.hpp"
#include "raw_journal.hpp"
#include <atomic>
#include <deque>
#include <list>

namespace kirino::broadcast {
class EventJournal;
struct WaitControl;

struct Ingress {
  bool accepted = false;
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
  std::list<std::weak_ptr<kirino::broadcast::WaitControl>> waiters;
  void invalidate_waiters(KirinoBroadcastAccessState);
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
  std::shared_ptr<kirino::broadcast::EventJournal> events;
  using CarouselKey = std::tuple<uint64_t, uint8_t, uint16_t>;

  struct ResourceCounts {
    size_t ready = 0, unsupported = 0, invalid = 0, limited = 0, resources = 0;
  };

  struct CarouselEntry {
    kirino::broadcast::ComponentContext context;
    std::unique_ptr<kirino::broadcast::Carousel> state;
    std::map<uint16_t, std::shared_ptr<const kirino::broadcast::PublishedModule>> resources;
    ResourceCounts counts;
    uint32_t wire_fault_reasons = 0;
    std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
  };

  std::map<CarouselKey, CarouselEntry> carousels;
  std::map<uint16_t, std::vector<CarouselEntry *>> carousel_routes;
  std::shared_ptr<const kirino::broadcast::CatalogContent> carousel_catalog;
  size_t carousel_modules = 0, published_resource_count = 0;
  uint64_t broadcast_content_revision = 0, broadcast_progress_revision = 0;
  uint64_t processed_catalog_revision = 0;
  void count_resources(CarouselEntry &, const kirino::broadcast::PublishedModule &, bool add);
  void prune_resources(CarouselEntry &, std::optional<uint16_t>);
  void build_module_resources(CarouselEntry &,
                              std::shared_ptr<const kirino::broadcast::CompletedModule>);
  KirinoAcquisitionItem resource_state() const;
  KirinoAcquisitionItem event_state() const;
  void refresh_carousels(KirinoObservationID, uint64_t);
  bool process_event(kirino::broadcast::Ingress &, KirinoBroadcastStamp,
                     KirinoBroadcastDiagnostics &);
  bool process_carousel(kirino::broadcast::Ingress &, KirinoBroadcastStamp,
                        KirinoBroadcastDiagnostics &);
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
