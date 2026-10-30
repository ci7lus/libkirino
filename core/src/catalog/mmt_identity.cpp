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

Identities::PreparedMMTInventory::PreparedMMTInventory(Identities &owner, uint64_t observer,
                                                       KirinoObservationID observation,
                                                       std::unique_lock<std::mutex> lock,
                                                       storage::RetainedLease transaction)
    : owner_(owner), observer_(observer), observation_(observation), lock_(std::move(lock)),
      transaction_(std::move(transaction)) {}

KirinoServiceID Identities::PreparedMMTInventory::service(const MMTServiceKey &key) const noexcept {
  const auto &state = committed_ ? owner_.mmt_state : candidate_;
  const auto observer = state.observers.find(observer_);
  if (observer == state.observers.end() || !observer->second.roster.contains(key))
    return {};
  const auto found = state.services.find(key);
  return found != state.services.end() && found->second.owners.contains(observer_)
             ? KirinoServiceID{owner_.source, found->second.value}
             : KirinoServiceID{};
}

Identities::TrackProof
Identities::PreparedMMTInventory::track(const MMTTrackKey &key) const noexcept {
  const auto &state = committed_ ? owner_.mmt_state : candidate_;
  const auto observer = state.observers.find(observer_);
  if (observer == state.observers.end())
    return {};
  const auto service = observer->second.roster.find(key.service);
  if (service == observer->second.roster.end())
    return {};
  const auto proof = service->second.tracks.find(key);
  const auto found = state.tracks.find(key);
  return proof != service->second.tracks.end() &&
                 proof->second.acquisition_epoch == observation_.acquisition_epoch &&
                 found != state.tracks.end() && found->second.owners.contains(observer_)
             ? TrackProof{{owner_.source, found->second.value}, proof->second.offset}
             : TrackProof{};
}

void Identities::PreparedMMTInventory::commit() noexcept {
  if (committed_)
    return;
  owner_.mmt_state = std::move(candidate_);
  owner_.mmt_reservation = std::move(installed_);
  committed_ = true;
}

KirinoStatus Identities::prepare_mmt_inventory(uint64_t owner, KirinoObservationID observation,
                                               std::span<const MMTDesiredService> desired,
                                               std::unique_ptr<PreparedMMTInventory> &out) {
  out.reset();
  if (observation.source.value != source.value || !observation.acquisition_epoch)
    return KIRINO_INVALID_DATA;
  if (desired.size() > max_entries)
    return KIRINO_LIMIT;
  size_t input_bytes = sizeof(PreparedMMTInventory) + 128;
  for (size_t i = 0; i < desired.size(); ++i) {
    const auto &service = desired[i];
    for (size_t j = 0; j < i; ++j)
      if (desired[j].service == service.service)
        return KIRINO_INVALID_DATA;
    if (service.service.package.empty())
      return KIRINO_INVALID_DATA;
    if (service.service.package.size() > max_name_bytes)
      return KIRINO_LIMIT;
    input_bytes += sizeof(service) + 512 + service.service.package.size();
    if (!service.current_mpt)
      continue;
    if (service.current_mpt->tracks.size() > max_entries)
      return KIRINO_LIMIT;
    for (const auto &track : service.current_mpt->tracks) {
      if (track.service != service.service || track.asset.empty())
        return KIRINO_INVALID_DATA;
      if (track.asset.size() > max_name_bytes - service.service.package.size())
        return KIRINO_LIMIT;
      input_bytes += sizeof(track) + 512 + service.service.package.size() + track.asset.size();
    }
  }
  return kirino::api::boundary([&] {
    std::unique_lock lock(mutex);
    const auto observer = mmt_state.observers.find(owner);
    if (observer == mmt_state.observers.end() || !same(observer->second.observation, observation))
      return KIRINO_CANCELLED;
    const auto previous_bytes = mmt_storage(mmt_state);
    if (input_bytes > max_transaction_bytes / 4 ||
        2 * previous_bytes > max_transaction_bytes - 4 * input_bytes)
      return KIRINO_LIMIT;
    storage::RetainedLease transaction(retained, previous_bytes + 4 * input_bytes);
    auto prepared = std::unique_ptr<PreparedMMTInventory>(new PreparedMMTInventory(
        *this, owner, observation, std::move(lock), std::move(transaction)));
    prepared->candidate_ = mmt_state;
    auto &updated = prepared->candidate_;
    auto &roster = updated.observers.at(owner).roster;
    for (auto entry = roster.begin(); entry != roster.end();) {
      if (std::any_of(desired.begin(), desired.end(),
                      [&](const auto &service) { return service.service == entry->first; })) {
        ++entry;
        continue;
      }
      retire_mmt(updated, owner, entry->first, entry->second);
      entry = roster.erase(entry);
    }
    for (const auto &service : desired) {
      auto &membership = roster[service.service];
      acquire(updated.services, service.service, owner,
              service.current_mpt ? service.current_mpt->offset : 0);
      membership.acquisition_epoch = service.current_mpt ? observation.acquisition_epoch : 0;
      if (!service.current_mpt) {
        for (auto &[track, proof] : membership.tracks) {
          (void)track;
          proof.acquisition_epoch = 0;
        }
        continue;
      }
      std::map<MMTTrackKey, MMTTrackObservation> tracks;
      for (const auto &track : service.current_mpt->tracks)
        tracks.emplace(
            track, MMTTrackObservation{service.current_mpt->offset, observation.acquisition_epoch});
      for (const auto &[key, old] : membership.tracks) {
        (void)old;
        if (tracks.contains(key))
          continue;
        const auto found = updated.tracks.find(key);
        if (found == updated.tracks.end())
          continue;
        found->second.owners.erase(owner);
        if (found->second.owners.empty())
          updated.tracks.erase(found);
      }
      for (const auto &[key, proof] : tracks)
        acquire(updated.tracks, key, owner, proof.offset);
      membership.tracks = std::move(tracks);
    }
    const auto bytes = mmt_storage(updated);
    if (bytes > max_state_bytes)
      return KIRINO_LIMIT;
    prepared->installed_ = prepared->transaction_.split(bytes);
    out = std::move(prepared);
    return KIRINO_OK;
  });
}

void Identities::invalidate_mmt_context(uint64_t owner, const mmt::ContextKey &context) noexcept {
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

void Identities::invalidate_mmt_service(uint64_t owner, const MMTServiceKey &key) noexcept {
  std::lock_guard lock(mutex);
  const auto observer = mmt_state.observers.find(owner);
  if (observer == mmt_state.observers.end())
    return;
  const auto service = observer->second.roster.find(key);
  if (service == observer->second.roster.end())
    return;
  service->second.acquisition_epoch = 0;
  for (auto &[track, proof] : service->second.tracks) {
    (void)track;
    proof.acquisition_epoch = 0;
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
