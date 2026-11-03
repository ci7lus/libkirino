// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
#include "mmt_identity.hpp"
#include "storage/retained_budget.hpp"
#include <atomic>
#include <compare>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace kirino::broadcast {
struct ProgramMapComponent;
}

namespace kirino::catalog {
struct ServiceKey {
  uint16_t tsid, sid;
  auto operator<=>(const ServiceKey &) const = default;
};

struct TrackKey {
  ServiceKey service;
  uint16_t pid;
  uint8_t type;
  auto operator<=>(const TrackKey &) const = default;
};

class Identities {
  const std::shared_ptr<storage::RetainedBudget> retained;
  storage::RetainedLease owner_reservation, ts_reservation, mmt_reservation;

  struct Entry {
    uint64_t value, touched, offset;
    std::set<uint64_t> owners;
  };

  using Roster = std::map<ServiceKey, std::set<TrackKey>>;

  struct State {
    std::map<ServiceKey, Entry> services;
    std::map<TrackKey, Entry> tracks;
    std::map<uint64_t, Roster> observers;
  } state;

  struct MMTTrackObservation {
    uint64_t offset = 0;
    uint64_t acquisition_epoch = 0;
  };

  struct MMTMembership {
    uint64_t acquisition_epoch = 0;
    std::map<MMTTrackKey, MMTTrackObservation> tracks;
  };

  struct MMTObserver {
    KirinoObservationID observation;
    std::map<MMTServiceKey, MMTMembership> roster;
  };

  struct MMTState {
    std::map<MMTServiceKey, Entry> services;
    std::map<MMTTrackKey, Entry> tracks;
    std::map<uint64_t, MMTObserver> observers;
  } mmt_state;

  KirinoSourceID source;
  mutable std::mutex mutex;
  uint64_t next = UINT64_C(1) << 32, sequence = 0;
  uint64_t allocate();
  static void retire(State &, uint64_t, ServiceKey, const std::set<TrackKey> &);
  template <class Key> Entry &acquire(std::map<Key, Entry> &, Key, uint64_t, uint64_t offset = 0);
  static size_t mmt_storage(const MMTState &);
  static size_t ts_storage(const State &);
  static void retire_mmt(MMTState &, uint64_t, const MMTServiceKey &, const MMTMembership &);
  Identities(KirinoSourceID, std::shared_ptr<storage::RetainedBudget>, storage::RetainedLease);

public:
  explicit Identities(KirinoSourceID, std::shared_ptr<storage::RetainedBudget> = {});
  static std::shared_ptr<Identities> create(KirinoSourceID,
                                            std::shared_ptr<storage::RetainedBudget>);
  void attach(uint64_t);
  void detach(uint64_t) noexcept;
  void pat(uint64_t, uint16_t, std::span<const std::pair<uint16_t, uint16_t>>);
  void pmt(uint64_t, uint16_t, uint16_t, std::span<const broadcast::ProgramMapComponent>,
           uint64_t offset);
  KirinoServiceID service(uint64_t, ServiceKey) const;
  KirinoTransport service_transport(KirinoServiceID) const;
  std::optional<ServiceKey> ts_service_key(KirinoServiceID) const;
  std::optional<MMTServiceKey> mmt_service_key(KirinoServiceID, size_t max_package_bytes) const;

  struct TrackProof {
    KirinoTrackID id;
    uint64_t offset;
  };

  class PreparedMMTInventory {
    friend class Identities;
    Identities &owner_;
    uint64_t observer_;
    KirinoObservationID observation_;
    std::unique_lock<std::mutex> lock_;
    storage::RetainedLease transaction_, installed_;
    MMTState candidate_;
    bool committed_ = false;
    PreparedMMTInventory(Identities &, uint64_t, KirinoObservationID, std::unique_lock<std::mutex>,
                         storage::RetainedLease);

  public:
    KirinoServiceID service(const MMTServiceKey &) const noexcept;
    TrackProof track(const MMTTrackKey &) const noexcept;
    void commit() noexcept;
  };

  KirinoStatus prepare_mmt_inventory(uint64_t, KirinoObservationID,
                                     std::span<const MMTDesiredService>,
                                     std::unique_ptr<PreparedMMTInventory> &);
  TrackProof track(uint64_t, TrackKey) const;
  KirinoStatus begin_mmt_observation(uint64_t, KirinoObservationID);
  void invalidate_mmt_context(uint64_t, const mmt::ContextKey &) noexcept;
  void invalidate_mmt_service(uint64_t, const MMTServiceKey &) noexcept;
  KirinoServiceID mmt_service(uint64_t, const MMTServiceKey &) const;
  TrackProof mmt_track(uint64_t, const MMTTrackKey &) const;
};
} // namespace kirino::catalog

struct KirinoMediaCatalog {
  std::atomic<size_t> references{1};
  KirinoMediaCatalogView view{};
  std::vector<KirinoMediaServiceView> services;
  std::vector<KirinoMediaTrackView> tracks;
  std::vector<std::vector<KirinoLanguageView>> languages;
  std::shared_ptr<const void> budget_reservation;
  std::shared_ptr<const void> backing; // Owns borrowed MMT transport and language bytes.
};
