// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "catalog_internal.hpp"
#include <algorithm>
using namespace kirino::catalog;

namespace {
constexpr size_t max_name_bytes = 1024, max_entries = 256;
constexpr size_t max_state_bytes = 4 * 1024 * 1024;
constexpr size_t max_transaction_bytes = 2 * max_state_bytes;

bool same(KirinoObservationID a, KirinoObservationID b) {
  return a.source.value == b.source.value && a.acquisition_epoch == b.acquisition_epoch;
}

size_t names(const MMTServiceKey &key) { return key.package.capacity(); }

size_t names(const MMTTrackKey &key) { return names(key.service) + key.asset.capacity(); }
} // namespace

size_t Identities::mmt_storage(const MMTState &value) {
  size_t bytes = 0;
  const auto count = [&](const auto &entries) {
    for (const auto &[key, entry] : entries) {
      bytes += sizeof(key) + sizeof(entry) + 128 + names(key);
      bytes += entry.owners.size() * (sizeof(uint64_t) + 128);
    }
  };
  count(value.services);
  count(value.tracks);
  for (const auto &[owner, observer] : value.observers) {
    (void)owner;
    bytes += sizeof(owner) + sizeof(MMTObserver) + 128;
    for (const auto &[service, membership] : observer.roster) {
      bytes += sizeof(service) + sizeof(membership) + 128 + names(service);
      for (const auto &[track, observation] : membership.tracks) {
        bytes += sizeof(track) + sizeof(observation) + 128 + names(track);
      }
    }
  }
  return bytes;
}

KirinoStatus Identities::begin_mmt_observation(uint64_t owner, KirinoObservationID observation) {
  if (!source.value || observation.source.value != source.value || !observation.acquisition_epoch)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    std::lock_guard lock(mutex);
    if (!state.observers.contains(owner))
      return KIRINO_CANCELLED;
    auto found = mmt_state.observers.find(owner);
    if (found != mmt_state.observers.end()) {
      if (observation.acquisition_epoch < found->second.observation.acquisition_epoch)
        return KIRINO_CANCELLED;
      if (!same(found->second.observation, observation)) {
        found->second.observation = observation;
      }
      return KIRINO_OK;
    }
    constexpr auto observer_bytes = sizeof(uint64_t) + sizeof(MMTObserver) + 128;
    if (mmt_storage(mmt_state) + observer_bytes > max_state_bytes)
      return KIRINO_LIMIT;
    const auto before = mmt_reservation.bytes();
    mmt_reservation.resize(before + observer_bytes);
    try {
      mmt_state.observers.emplace(owner, MMTObserver{observation, {}});
    } catch (...) {
      mmt_reservation.resize(before);
      throw;
    }
    return KIRINO_OK;
  });
}

void Identities::retire_mmt(MMTState &value, uint64_t owner, const MMTServiceKey &service,
                            const MMTMembership &membership) {
  for (const auto &[key, proof] : membership.tracks) {
    (void)proof;
    auto found = value.tracks.find(key);
    if (found == value.tracks.end())
      continue;
    found->second.owners.erase(owner);
    if (found->second.owners.empty())
      value.tracks.erase(found);
  }
  auto found = value.services.find(service);
  if (found == value.services.end())
    return;
  found->second.owners.erase(owner);
  if (found->second.owners.empty())
    value.services.erase(found);
}

KirinoStatus Identities::mpt(uint64_t owner, KirinoObservationID observation,
                             const MMTServiceKey &service, std::span<const MMTTrackKey> tracks,
                             uint64_t offset) {
  if (observation.source.value != source.value || !observation.acquisition_epoch ||
      service.package.empty())
    return KIRINO_INVALID_DATA;
  if (service.package.size() > max_name_bytes || tracks.size() > max_entries)
    return KIRINO_LIMIT;
  size_t input_bytes = sizeof(service) + 512 + service.package.size();
  for (const auto &track : tracks) {
    if (track.service != service || track.asset.empty())
      return KIRINO_INVALID_DATA;
    if (track.asset.size() > max_name_bytes - service.package.size())
      return KIRINO_LIMIT;
    input_bytes += sizeof(track) + 512 + service.package.size() + track.asset.size();
  }
  return kirino::api::boundary([&] {
    std::lock_guard lock(mutex);
    auto observer = mmt_state.observers.find(owner);
    if (observer == mmt_state.observers.end() || !same(observer->second.observation, observation))
      return KIRINO_CANCELLED;
    const auto previous_bytes = mmt_storage(mmt_state);
    if (2 * previous_bytes + 4 * input_bytes + 4 * service.package.size() > max_transaction_bytes)
      return KIRINO_LIMIT;
    storage::RetainedLease transaction(retained, previous_bytes + 4 * input_bytes +
                                                     4 * service.package.size());
    auto updated = mmt_state;
    auto &roster = updated.observers.at(owner).roster;
    auto &previous = roster[service];
    std::map<MMTTrackKey, MMTTrackObservation> desired;
    for (const auto &track : tracks)
      desired.emplace(track, MMTTrackObservation{offset, observation.acquisition_epoch});
    for (const auto &[key, old_proof] : previous.tracks) {
      (void)old_proof;
      if (desired.contains(key))
        continue;
      auto found = updated.tracks.find(key);
      if (found == updated.tracks.end())
        continue;
      found->second.owners.erase(owner);
      if (found->second.owners.empty())
        updated.tracks.erase(found);
    }
    acquire(updated.services, service, owner, offset);
    for (const auto &[track, proof] : desired)
      acquire(updated.tracks, track, owner, proof.offset);
    previous.acquisition_epoch = observation.acquisition_epoch;
    previous.tracks = std::move(desired);
    if (mmt_storage(updated) > max_state_bytes)
      return KIRINO_LIMIT;
    auto next_reservation = transaction.split(mmt_storage(updated));
    static_assert(std::is_nothrow_move_assignable_v<MMTState>);
    mmt_state = std::move(updated);
    mmt_reservation = std::move(next_reservation);
    return KIRINO_OK;
  });
}

KirinoStatus Identities::package_list(uint64_t owner, KirinoObservationID observation,
                                      uint32_t context,
                                      std::span<const MMTPackageObservation> packages,
                                      uint64_t offset) {
  if (observation.source.value != source.value || !observation.acquisition_epoch)
    return KIRINO_INVALID_DATA;
  if (packages.size() > max_entries)
    return KIRINO_LIMIT;
  size_t input_bytes = 0;
  for (const auto &package : packages) {
    if (package.service.context != context || package.service.package.empty())
      return KIRINO_INVALID_DATA;
    if (package.service.package.size() > max_name_bytes)
      return KIRINO_LIMIT;
    input_bytes += sizeof(package) + 512 + package.service.package.size();
  }
  return kirino::api::boundary([&] {
    std::lock_guard lock(mutex);
    const auto observer = mmt_state.observers.find(owner);
    if (observer == mmt_state.observers.end() || !same(observer->second.observation, observation))
      return KIRINO_CANCELLED;
    const auto previous_bytes = mmt_storage(mmt_state);
    if (2 * previous_bytes + 4 * input_bytes > max_transaction_bytes)
      return KIRINO_LIMIT;
    storage::RetainedLease transaction(retained, previous_bytes + 4 * input_bytes);
    auto updated = mmt_state;
    std::map<MMTServiceKey, MMTTrackAcquisition> desired;
    for (const auto &package : packages) {
      const auto [position, inserted] = desired.emplace(package.service, package.tracks);
      if (!inserted && position->second != package.tracks)
        return KIRINO_INVALID_DATA;
    }
    auto &roster = updated.observers.at(owner).roster;
    for (auto entry = roster.begin(); entry != roster.end();) {
      if (entry->first.context != context || desired.contains(entry->first)) {
        ++entry;
        continue;
      }
      retire_mmt(updated, owner, entry->first, entry->second);
      entry = roster.erase(entry);
    }
    for (const auto &[service, acquisition] : desired) {
      auto &previous = roster[service];
      if (acquisition == MMTTrackAcquisition::await_mpt)
        for (auto &[key, proof] : previous.tracks) {
          (void)key;
          proof.acquisition_epoch = 0;
        }
      acquire(updated.services, service, owner, offset);
      previous.acquisition_epoch = observation.acquisition_epoch;
    }
    const auto bytes = mmt_storage(updated);
    if (bytes > max_state_bytes)
      return KIRINO_LIMIT;
    auto next_reservation = transaction.split(bytes);
    static_assert(std::is_nothrow_move_assignable_v<MMTState>);
    mmt_state = std::move(updated);
    mmt_reservation = std::move(next_reservation);
    return KIRINO_OK;
  });
}

void Identities::invalidate_mmt_context(uint64_t owner, uint32_t context) noexcept {
  std::lock_guard lock(mutex);
  const auto observer = mmt_state.observers.find(owner);
  if (observer == mmt_state.observers.end())
    return;
  for (auto &[service, membership] : observer->second.roster) {
    if (service.context != context)
      continue;
    membership.acquisition_epoch = 0;
    for (auto &[track, proof] : membership.tracks) {
      (void)track;
      proof.acquisition_epoch = 0;
    }
  }
}

KirinoServiceID Identities::mmt_service(uint64_t owner, const MMTServiceKey &key) const {
  std::lock_guard lock(mutex);
  const auto observer = mmt_state.observers.find(owner);
  if (observer == mmt_state.observers.end())
    return {};
  const auto membership = observer->second.roster.find(key);
  if (membership == observer->second.roster.end() ||
      membership->second.acquisition_epoch != observer->second.observation.acquisition_epoch)
    return {};
  auto found = mmt_state.services.find(key);
  return found != mmt_state.services.end() && found->second.owners.contains(owner)
             ? KirinoServiceID{source, found->second.value}
             : KirinoServiceID{};
}

Identities::TrackProof Identities::mmt_track(uint64_t owner, const MMTTrackKey &key) const {
  std::lock_guard lock(mutex);
  auto found = mmt_state.tracks.find(key);
  auto observer = mmt_state.observers.find(owner);
  if (found == mmt_state.tracks.end() || !found->second.owners.contains(owner) ||
      observer == mmt_state.observers.end())
    return {};
  auto service = observer->second.roster.find(key.service);
  if (service == observer->second.roster.end() ||
      service->second.acquisition_epoch != observer->second.observation.acquisition_epoch)
    return {};
  auto track = service->second.tracks.find(key);
  return track != service->second.tracks.end() &&
                 track->second.acquisition_epoch == observer->second.observation.acquisition_epoch
             ? TrackProof{{source, found->second.value}, track->second.offset}
             : TrackProof{};
}
