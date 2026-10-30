// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "carousel.hpp"
#include "catalog.hpp"
#include "module_resources.hpp"
#include "raw_journal.hpp"
#include "work.hpp"
#include <atomic>
#include <deque>
#include <list>

namespace kirino::broadcast {
class EventJournal;
struct WaitControl;

struct Ingress {
  bool accepted = false;
  uint64_t loss_generation = 0;
  TSSectionObservation section;
  KirinoServiceID service{};
  std::shared_ptr<const analysis::SectionData> receipt;
  std::unique_ptr<BroadcastLease> lease;
};

struct Publication {
  KirinoBroadcastSummary summary{};
  std::shared_ptr<const CatalogContent> catalog;
  uint64_t catalog_revision = 0;
  std::shared_ptr<RawJournal> raw;
  uint64_t loss_generation = 0;
};

struct DIIIdentity {
  KirinoServiceID service{};
  uint16_t service_id = 0, pid = 0;
  uint8_t component_tag = 0;
};

struct DIIProjection {
  KirinoBroadcastDIIComponentView view{};
  std::vector<KirinoBroadcastDIIModuleView> modules;
  std::unique_ptr<BroadcastLease> lease;
};

struct ModuleChangeRecord {
  KirinoBroadcastModuleChange module{};
  uint64_t sequence = 0;
  bool catalog = false;
  std::optional<DIIIdentity> dii;
};
} // namespace kirino::broadcast

struct KirinoBroadcast {
  std::atomic<size_t> references{1};
  KirinoBroadcastLimits limits;
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  mutable std::mutex ingress_mutex;
  KirinoBroadcastWorkCounters work_counters{};
  std::array<std::atomic<uint64_t>, 8> handoff_bins{};
  std::atomic<uint64_t> handoff_bytes{0};
  std::atomic<uint64_t> handoff_calls{0}, handoff_total_ns{0}, handoff_max_ns{0};
  std::mutex process_mutex;
  kirino::analysis::TSState *attached = nullptr;
  kirino::broadcast::CatalogRequest request;
  KirinoObservationID observation{};
  uint64_t generation = 0, processed_generation = UINT64_MAX;
  std::deque<kirino::broadcast::Ingress> ingress;
  size_t ingress_bytes = 0;
  bool pending_gap = false;
  uint32_t gap_reasons = 0;
  uint64_t loss_generation = 0, state_serial = 0, catalog_state_revision = 0;
  void gap_locked(uint32_t);
  void note_gap(uint32_t);
  std::list<std::weak_ptr<kirino::broadcast::WaitControl>> waiters;
  void invalidate_waiters(KirinoBroadcastAccessState);
  void revalidate_waiters();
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
    bool current = false;
    std::map<uint16_t, kirino::broadcast::ModuleKey> announced;
    std::unique_ptr<kirino::broadcast::BroadcastLease> announced_lease;
    uint32_t wire_fault_reasons = 0;
    uint32_t dii_fault_reasons = 0;
    uint64_t dii_content_revision = 0;
    std::shared_ptr<const kirino::broadcast::DIIProjection> dii_projection;
    std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
  };

  std::map<CarouselKey, CarouselEntry> carousels;
  std::map<uint16_t, std::vector<CarouselEntry *>> carousel_routes;
  std::shared_ptr<const kirino::broadcast::CatalogContent> carousel_catalog;
  size_t carousel_modules = 0, published_resource_count = 0;
  uint64_t broadcast_content_revision = 0, broadcast_progress_revision = 0;
  uint64_t processed_catalog_revision = 0;
  std::vector<kirino::broadcast::ModuleChangeRecord> changes;
  std::unique_ptr<kirino::broadcast::BroadcastLease> changes_lease;
  size_t change_head = 0;
  uint64_t next_change = 1, change_loss = 0;
  KirinoBroadcastModuleChange module_summary(const kirino::broadcast::ModuleKey &) const;
  void record_change(const kirino::broadcast::ModuleKey &, bool deleted = false);
  void record_catalog_change();
  void record_dii_change(CarouselEntry &);
  std::shared_ptr<const kirino::broadcast::DIIProjection> project_dii(CarouselEntry &);
  void append_change(kirino::broadcast::ModuleChangeRecord);
  void announce_roster(CarouselEntry &, bool state_changed);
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
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};

struct KirinoBroadcastDelta {
  std::atomic<size_t> references{1};
  KirinoBroadcastDeltaView view{};
  std::vector<KirinoBroadcastModuleChange> modules;
  std::vector<KirinoBroadcastDIIComponentView> diis;
  std::vector<std::shared_ptr<const kirino::broadcast::DIIProjection>> dii_owners;
  std::unique_ptr<KirinoBroadcastSnapshot, decltype(&kirino_broadcast_snapshot_release)> catalog{
      nullptr, kirino_broadcast_snapshot_release};
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};
