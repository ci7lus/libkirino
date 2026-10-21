// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "budget.hpp"
#include "catalog.hpp"
#include "event_authority.hpp"
#include <deque>
#include <kirino/broadcast_events.h>
#include <variant>

namespace kirino::broadcast {
KirinoBroadcastEventView event_view(const struct EventRecord &, size_t);
using EventObservation = std::variant<SemanticEvent, NPTReferenceObservation>;

struct EventRecord {
  KirinoBroadcastStamp stamp{};
  ComponentContext context;
  uint16_t group = 0;
  uint8_t version = 0;
  uint64_t first_sequence = 0, last_sequence = 0;
  std::vector<EventObservation> observations;
  std::unique_ptr<BroadcastLease> lease;
};
struct BaselineNPT;
KirinoBroadcastEventView npt_view(const BaselineNPT &);

struct BaselineNPT {
  KirinoBroadcastStamp stamp{};
  ComponentContext context;
  NPTReferenceObservation reference;
};

class EventJournal {
  using Scope = std::tuple<uint64_t, uint8_t, uint16_t>;

  struct Stream {
    EventAuthority authority;
    ComponentContext context;
    std::unique_ptr<BroadcastLease> lease;
    bool complete = false;
    uint8_t data_event = 0;
    size_t bytes = 0, authority_records = 0, authority_storage = 0;
    KirinoAcquisitionItem quality{};
    std::map<uint8_t, BaselineNPT> baseline;
  };

  std::shared_ptr<BroadcastBudget> budget_;
  KirinoBroadcastLimits limits_;
  KirinoObservationID observation_{};
  uint64_t request_ = 0, next_ = 1, loss_revision_ = 0, evicted_through_ = 0;
  uint32_t loss_reasons_ = 0;
  uint64_t first_lost_ = 0, last_lost_ = 0;
  size_t dedupe_records_ = 0, dedupe_bytes_ = 0;
  size_t event_count_ = 0, payload_bytes_ = 0;
  std::map<Scope, Stream> streams_;
  std::deque<std::shared_ptr<const EventRecord>> history_;

  void retain_stream(Stream &, std::unique_ptr<BroadcastLease> &);

public:
  EventJournal(std::shared_ptr<BroadcastBudget>, KirinoBroadcastLimits, KirinoObservationID,
               uint64_t request);
  CarouselStatus accept(std::span<const std::byte>, const ComponentContext &,
                        const KirinoBroadcastStamp &);
  std::unique_ptr<struct KirinoBroadcastEventPage> page(const KirinoBroadcastCursor *, size_t);
  KirinoAcquisitionItem coverage(size_t expected_components = 0) const;
  KirinoBroadcastCursor cursor() const;
  void gap(uint32_t);
  void note_loss(uint32_t);
  void retain_components(std::span<const ComponentContext>);
  std::vector<BaselineNPT> baseline() const;
  size_t baseline_count() const;

  uint64_t sequence() const { return next_ - 1; }

  uint64_t loss_revision() const { return loss_revision_; }

  uint32_t loss_reasons() const { return loss_reasons_; }
};
} // namespace kirino::broadcast

struct KirinoBroadcastEventPage {
  std::atomic<size_t> references{1};
  KirinoBroadcastEventPageView view{};
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  std::vector<KirinoBroadcastEventView> events;
  std::vector<std::shared_ptr<const kirino::broadcast::EventRecord>> owners;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};

struct KirinoBroadcastBaseline {
  std::atomic<size_t> references{1};
  KirinoBroadcastBaselineView view{};
  std::shared_ptr<kirino::broadcast::BroadcastBudget> budget;
  KirinoBroadcastSnapshotView catalog_view{};
  std::shared_ptr<const kirino::broadcast::CatalogContent> catalog;
  std::vector<kirino::broadcast::BaselineNPT> reference_values;
  std::vector<KirinoBroadcastEventView> views;
  std::unique_ptr<kirino::broadcast::BroadcastLease> lease;
};
