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
} // namespace

uint64_t Identities::allocate() {
  if (next == UINT64_MAX)
    limit();
  return next++;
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
  if (state.observers.size() == max_observers)
    limit();
  state.observers.try_emplace(owner);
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
  std::lock_guard lock(mutex);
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
  state = std::move(updated);
}

void Identities::pmt(uint64_t owner, uint16_t tsid, uint16_t sid,
                     std::span<const kirino::broadcast::ProgramMapComponent> components,
                     uint64_t offset) {
  std::lock_guard lock(mutex);
  ServiceKey service{tsid, sid};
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
  state = std::move(updated);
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
