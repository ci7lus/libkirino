// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "catalog_internal.hpp"
#include "si/detail/section_assembler.hpp"
#include <algorithm>
#include <limits>
#include <type_traits>
using namespace kirino::catalog;

namespace {
constexpr size_t max_entries = 256, max_observers = 16;

void limit() { throw kirino::api::Error{KIRINO_LIMIT}; }

constexpr size_t observer_bytes = sizeof(uint64_t) + 128;
} // namespace

Identities::Identities(KirinoSourceID s, std::shared_ptr<kirino::storage::RetainedBudget> parent)
    : Identities(s, std::move(parent), {}) {}

Identities::Identities(KirinoSourceID s, std::shared_ptr<kirino::storage::RetainedBudget> parent,
                       storage::RetainedLease owner)
    : retained(parent ? std::move(parent)
                      : std::make_shared<kirino::storage::RetainedBudget>(8 * 1024 * 1024)),
      owner_reservation(owner.bytes() ? std::move(owner)
                                      : storage::RetainedLease(retained, sizeof(Identities) + 128)),
      ts_reservation(retained, 0), mmt_reservation(retained, 0), source(s) {}

std::shared_ptr<Identities>
Identities::create(KirinoSourceID s, std::shared_ptr<kirino::storage::RetainedBudget> parent) {
  if (!parent)
    parent = std::make_shared<storage::RetainedBudget>(8 * 1024 * 1024);
  storage::RetainedLease owner(parent, sizeof(Identities) + 128);
  return std::shared_ptr<Identities>(new Identities(s, std::move(parent), std::move(owner)));
}

size_t Identities::ts_storage(const State &value) {
  size_t bytes = 0;
  const auto entries = [&](const auto &items) {
    for (const auto &[key, entry] : items)
      bytes += sizeof(key) + sizeof(entry) + 128 + entry.owners.size() * observer_bytes;
  };
  entries(value.services);
  entries(value.tracks);
  for (const auto &[owner, roster] : value.observers) {
    bytes += sizeof(owner) + sizeof(roster) + 128;
    for (const auto &[service, tracks] : roster)
      bytes += sizeof(service) + sizeof(tracks) + 128 + tracks.size() * (sizeof(TrackKey) + 128);
  }
  return bytes;
}

uint64_t Identities::allocate() {
  if (next == UINT64_MAX)
    limit();
  return next++;
}

KirinoTransport Identities::service_transport(KirinoServiceID id) const {
  std::lock_guard lock(mutex);
  if (id.source.value != source.value)
    return KIRINO_TRANSPORT_UNKNOWN;
  for (const auto &[key, entry] : state.services)
    if (entry.value == id.value)
      return KIRINO_TRANSPORT_TS;
  for (const auto &[key, entry] : mmt_state.services)
    if (entry.value == id.value)
      return KIRINO_TRANSPORT_MMT;
  return KIRINO_TRANSPORT_UNKNOWN;
}

std::optional<ServiceKey> Identities::ts_service_key(KirinoServiceID id) const {
  std::lock_guard lock(mutex);
  if (id.source.value == source.value)
    for (const auto &[key, entry] : state.services)
      if (entry.value == id.value)
        return key;
  return std::nullopt;
}

std::optional<MMTServiceKey> Identities::mmt_service_key(KirinoServiceID id, size_t maximum) const {
  std::lock_guard lock(mutex);
  if (id.source.value == source.value)
    for (const auto &[key, entry] : mmt_state.services)
      if (entry.value == id.value) {
        if (key.package.size() > maximum)
          throw kirino::api::Error{KIRINO_LIMIT};
        return key;
      }
  return std::nullopt;
}

template <class Key>
Identities::Entry &Identities::acquire(std::map<Key, Entry> &entries, Key key, uint64_t owner,
                                       uint64_t offset) {
  auto found = entries.find(key);
  if (found == entries.end()) {
    const auto other = [&] {
      if constexpr (std::is_same_v<Key, ServiceKey>)
        return mmt_state.services.size();
      else if constexpr (std::is_same_v<Key, TrackKey>)
        return mmt_state.tracks.size();
      else if constexpr (std::is_same_v<Key, MMTServiceKey>)
        return state.services.size();
      else
        return state.tracks.size();
    }();
    if (entries.size() + other >= max_entries) {
      auto oldest = entries.end();
      for (auto i = entries.begin(); i != entries.end(); ++i)
        if (i->second.owners.empty() &&
            (oldest == entries.end() || i->second.touched < oldest->second.touched))
          oldest = i;
      if (oldest == entries.end())
        limit();
      entries.erase(oldest);
    }
    found = entries.emplace(key, Entry{allocate(), ++sequence, offset, {}}).first;
  }
  found->second.owners.insert(owner);
  found->second.touched = ++sequence;
  return found->second;
}

void Identities::attach(uint64_t owner) {
  std::lock_guard lock(mutex);
  if (state.observers.contains(owner))
    return;
  if (state.observers.size() == max_observers)
    limit();
  const auto before = ts_reservation.bytes();
  ts_reservation.resize(before + sizeof(uint64_t) + sizeof(Roster) + 128);
  try {
    state.observers.try_emplace(owner);
  } catch (...) {
    ts_reservation.resize(before);
    throw;
  }
}

void Identities::detach(uint64_t owner) noexcept {
  std::lock_guard lock(mutex);
  state.observers.erase(owner);
  mmt_state.observers.erase(owner);
  for (auto &[key, entry] : mmt_state.services) {
    (void)key;
    entry.owners.erase(owner);
  }
  for (auto &[key, entry] : mmt_state.tracks) {
    (void)key;
    entry.owners.erase(owner);
  }
  for (auto &[key, entry] : state.services) {
    (void)key;
    entry.owners.erase(owner);
  }
  for (auto &[key, entry] : state.tracks) {
    (void)key;
    entry.owners.erase(owner);
  }
  ts_reservation.resize(ts_storage(state));
  mmt_reservation.resize(mmt_storage(mmt_state));
}

void Identities::retire(State &s, uint64_t owner, ServiceKey key,
                        const std::set<TrackKey> &tracks) {
  for (const auto &t : tracks) {
    auto i = s.tracks.find(t);
    if (i != s.tracks.end()) {
      i->second.owners.erase(owner);
      if (i->second.owners.empty())
        s.tracks.erase(i);
    }
  }
  auto i = s.services.find(key);
  if (i != s.services.end()) {
    i->second.owners.erase(owner);
    if (i->second.owners.empty())
      s.services.erase(i);
  }
}

void Identities::pat(uint64_t owner, uint16_t tsid,
                     std::span<const std::pair<uint16_t, uint16_t>> programs) {
  if (programs.size() > max_entries)
    limit();
  std::lock_guard lock(mutex);
  constexpr auto per_service = sizeof(ServiceKey) + sizeof(Entry) + 128 + observer_bytes +
                               sizeof(ServiceKey) + sizeof(std::set<TrackKey>) + 128 +
                               sizeof(ServiceKey) + 128;
  storage::RetainedLease transaction(retained, ts_storage(state) + programs.size() * per_service);
  auto updated = state;
  auto &roster = updated.observers.at(owner);
  std::set<ServiceKey> desired;
  for (auto [sid, pid] : programs) {
    (void)pid;
    desired.insert({tsid, sid});
  }
  for (auto i = roster.begin(); i != roster.end();) {
    if (!desired.contains(i->first)) {
      retire(updated, owner, i->first, i->second);
      i = roster.erase(i);
    } else
      ++i;
  }
  for (auto i = updated.tracks.begin(); i != updated.tracks.end();)
    if (i->first.service.tsid == tsid && !desired.contains(i->first.service) &&
        i->second.owners.empty())
      i = updated.tracks.erase(i);
    else
      ++i;
  for (auto i = updated.services.begin(); i != updated.services.end();)
    if (i->first.tsid == tsid && !desired.contains(i->first) && i->second.owners.empty())
      i = updated.services.erase(i);
    else
      ++i;
  for (auto key : desired) {
    acquire(updated.services, key, owner);
    roster.try_emplace(key);
  }
  auto next_reservation = transaction.split(ts_storage(updated));
  static_assert(std::is_nothrow_move_assignable_v<State>);
  state = std::move(updated);
  ts_reservation = std::move(next_reservation);
}

void Identities::pmt(uint64_t owner, uint16_t tsid, uint16_t sid,
                     std::span<const kirino::broadcast::ProgramMapComponent> components,
                     uint64_t offset) {
  if (components.size() > max_entries)
    limit();
  std::lock_guard lock(mutex);
  ServiceKey service{tsid, sid};
  const auto existing = state.observers.at(owner).find(service);
  if (existing == state.observers.at(owner).end())
    return;
  constexpr auto per_track =
      sizeof(TrackKey) + sizeof(Entry) + 128 + observer_bytes + sizeof(TrackKey) + 128;
  storage::RetainedLease transaction(retained, ts_storage(state) + components.size() * per_track);
  auto updated = state;
  auto &roster = updated.observers.at(owner);
  auto found = roster.find(service);
  if (found == roster.end())
    return;
  std::set<TrackKey> desired;
  for (const auto &c : components)
    desired.insert({service, c.elementary_pid, c.stream_type});
  for (auto i = updated.tracks.begin(); i != updated.tracks.end();)
    if (i->first.service == service && !desired.contains(i->first) && i->second.owners.empty())
      i = updated.tracks.erase(i);
    else
      ++i;
  for (auto old : found->second)
    if (!desired.contains(old)) {
      auto i = updated.tracks.find(old);
      if (i != updated.tracks.end()) {
        i->second.owners.erase(owner);
        if (i->second.owners.empty())
          updated.tracks.erase(i);
      }
    }
  for (auto key : desired)
    acquire(updated.tracks, key, owner, offset);
  found->second = std::move(desired);
  auto next_reservation = transaction.split(ts_storage(updated));
  state = std::move(updated);
  ts_reservation = std::move(next_reservation);
}

KirinoServiceID Identities::service(uint64_t owner, ServiceKey key) const {
  std::lock_guard lock(mutex);
  auto i = state.services.find(key);
  return i != state.services.end() && i->second.owners.contains(owner)
             ? KirinoServiceID{source, i->second.value}
             : KirinoServiceID{};
}

Identities::TrackProof Identities::track(uint64_t owner, TrackKey key) const {
  std::lock_guard lock(mutex);
  auto i = state.tracks.find(key);
  return i != state.tracks.end() && i->second.owners.contains(owner)
             ? TrackProof{{source, i->second.value}, i->second.offset}
             : TrackProof{};
}

template Identities::Entry &Identities::acquire(std::map<MMTServiceKey, Entry> &, MMTServiceKey,
                                                uint64_t, uint64_t);
template Identities::Entry &Identities::acquire(std::map<MMTTrackKey, Entry> &, MMTTrackKey,
                                                uint64_t, uint64_t);
