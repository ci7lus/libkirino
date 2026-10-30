// SPDX-License-Identifier: MPL-2.0
#include "catalog.hpp"
#include <aribtlv/types.hpp>

namespace kirino::mmt {
namespace {
UdpFlow flow(const aribtlv::UdpFlow &value) {
  if (value.ip_version != 4 && value.ip_version != 6)
    throw api::Error{KIRINO_INVALID_DATA};
  return {value.ip_version, value.source, value.destination, value.source_port,
          value.destination_port};
}

void charge(size_t &cost, size_t count, size_t width, const Limits &limits) {
  if (cost > limits.max_metadata_bytes ||
      (width && count > (limits.max_metadata_bytes - cost) / width))
    throw api::Error{KIRINO_LIMIT};
  cost += count * width;
}

bool same(const AssetTiming &a, const aribtlv::AssetTiming &b) {
  if (a.packet_id != b.packet_id || a.declared_timescale != b.declared_timescale ||
      a.asset.size() != b.asset_id.size() ||
      !std::equal(a.asset.begin(), a.asset.end(), b.asset_id.begin()) ||
      a.timestamps.size() != b.timestamps.size() ||
      a.extended_timestamps.size() != b.extended_timestamps.size())
    return false;
  for (size_t i = 0; i < a.timestamps.size(); ++i)
    if (a.timestamps[i].sequence != b.timestamps[i].sequence ||
        a.timestamps[i].ntp != b.timestamps[i].ntp)
      return false;
  for (size_t i = 0; i < a.extended_timestamps.size(); ++i) {
    const auto &x = a.extended_timestamps[i];
    const auto &y = b.extended_timestamps[i];
    if (x.sequence != y.sequence || x.pts_offset_type != y.pts_offset_type ||
        x.leap_indicator != y.leap_indicator || x.decoding_time_offset != y.decoding_time_offset ||
        x.uniform_pts_offsets != y.uniform_pts_offsets ||
        x.dts_pts_offsets.size() != y.dts_pts_offsets.size() ||
        x.pts_offsets.size() != y.pts_offsets.size() ||
        !std::equal(x.dts_pts_offsets.begin(), x.dts_pts_offsets.end(),
                    y.dts_pts_offsets.begin()) ||
        !std::equal(x.pts_offsets.begin(), x.pts_offsets.end(), y.pts_offsets.begin()))
      return false;
  }
  return true;
}

void replace(auto &values, auto value, auto matches) {
  const auto found = std::find_if(values.begin(), values.end(), matches);
  if (found == values.end())
    values.push_back(std::move(value));
  else
    *found = std::move(value);
}
} // namespace

void Catalog::accept_flow(const aribtlv::FlowBinding &value) {
  const auto tuple = flow(value.flow);
  const FlowBinding *previous = nullptr;
  if (current_)
    for (const auto &entry : current_->flows)
      if (entry->context_id == value.context_id)
        previous = entry.get();
  if (previous && previous->flow == tuple)
    return;
  if (!previous && current_ && current_->flows.size() >= evidence_limit())
    throw api::Error{KIRINO_LIMIT};
  const auto generation = previous ? previous->generation : 0;
  if (generation == UINT64_MAX)
    throw api::Error{KIRINO_LIMIT};
  auto reservation = budget_.reserve(StorageKind::catalog, sizeof(FlowBinding) + 256);
  auto binding = std::make_shared<FlowBinding>();
  binding->reservation_ = std::move(reservation);
  binding->context_id = value.context_id;
  binding->flow = tuple;
  binding->generation = generation + 1;
  binding->observed_offset = value.input_offset;
  auto next = updated_root(Change::route);
  if (previous)
    for (auto &[key, pending] : pending_)
      if (key.source.context_id == value.context_id) {
        pending = {};
        for (const auto &program : current_->programs)
          if (program->subject == key)
            pending.version = program->version;
      }
  if (previous && next->inventory) {
    const auto &old = *next->inventory;
    size_t cost = sizeof(Inventory) + 256;
    charge(cost, old.services.size(), sizeof(Inventory::Service), budget_.limits());
    charge(cost, old.tracks.size(), sizeof(std::shared_ptr<const TrackConfiguration>),
           budget_.limits());
    for (const auto &service : old.services)
      charge(cost, service.transport.package.size(), 1, budget_.limits());
    auto lease = budget_.reserve(StorageKind::catalog, cost);
    auto inventory = std::make_shared<Inventory>();
    inventory->reservation_ = std::move(lease);
    inventory->revision = old.revision;
    inventory->services.reserve(old.services.size());
    inventory->tracks.reserve(old.tracks.size());
    for (const auto &service : old.services) {
      auto copy = service;
      if (copy.transport.context == value.context_id) {
        copy.mpt_acquired = false;
        copy.mpt_source_packet.reset();
        copy.unsupported_assets = 0;
      }
      inventory->services.push_back(std::move(copy));
    }
    for (const auto &track : old.tracks)
      if (track->data.transport.service.context != value.context_id)
        inventory->tracks.push_back(track);
    next->inventory = std::move(inventory);
  }
  replace(next->flows, std::move(binding),
          [&](const auto &old) { return old->context_id == value.context_id; });
  current_ = std::move(next);
}

void Catalog::accept_ntp(const aribtlv::NtpObservation &value) {
  const auto tuple = flow(value.flow);
  const NtpObservation *previous = nullptr;
  if (current_)
    for (const auto &entry : current_->ntp)
      if (entry->flow == tuple)
        previous = entry.get();
  if (previous && previous->header == value.header)
    return;
  if (!previous && current_ && current_->ntp.size() >= evidence_limit())
    throw api::Error{KIRINO_LIMIT};
  auto reservation = budget_.reserve(StorageKind::catalog, sizeof(NtpObservation) + 256);
  auto observation = std::make_shared<NtpObservation>();
  observation->reservation_ = std::move(reservation);
  observation->flow = tuple;
  observation->header = value.header;
  observation->observed_offset = value.input_offset;
  auto next = updated_root(Change::clock);
  replace(next->ntp, std::move(observation), [&](const auto &old) { return old->flow == tuple; });
  current_ = std::move(next);
}

void Catalog::accept_mpt(const aribtlv::MptSnapshot &value, KirinoServiceID id) {
  if (!id.value || id.source.value != observation_.source.value)
    throw api::Error{KIRINO_INVALID_DATA};
  uint64_t generation = 0;
  const MptEvidence *previous = nullptr;
  if (current_) {
    for (const auto &entry : current_->flows)
      if (entry->context_id == value.context_id)
        generation = entry->generation;
    for (const auto &entry : current_->mpt_evidence)
      if (entry->id.value == id.value)
        previous = entry.get();
  }
  if (previous && previous->route_generation == generation &&
      previous->source_packet_id == value.source_packet_id &&
      previous->assets.size() == value.asset_timing.size() &&
      std::equal(previous->assets.begin(), previous->assets.end(), value.asset_timing.begin(),
                 [](const auto &a, const auto &b) { return same(a, b); }))
    return;
  if (!previous && current_ && current_->mpt_evidence.size() >= evidence_limit())
    throw api::Error{KIRINO_LIMIT};
  const auto &limits = budget_.limits();
  size_t cost = sizeof(MptEvidence) + 256;
  charge(cost, value.package_id.size(), 1, limits);
  charge(cost, value.asset_timing.size(), sizeof(AssetTiming) + 128, limits);
  for (const auto &asset : value.asset_timing) {
    charge(cost, asset.asset_id.size(), 1, limits);
    charge(cost, asset.timestamps.size(), sizeof(MpuTimestamp), limits);
    charge(cost, asset.extended_timestamps.size(), sizeof(MpuExtendedTimestamp) + 128, limits);
    for (const auto &timing : asset.extended_timestamps) {
      charge(cost, timing.dts_pts_offsets.size(), sizeof(uint16_t), limits);
      charge(cost, timing.pts_offsets.size(), sizeof(uint16_t), limits);
    }
  }
  auto reservation = budget_.reserve(StorageKind::catalog, cost);
  auto evidence = std::make_shared<MptEvidence>();
  evidence->reservation_ = std::move(reservation);
  evidence->id = id;
  evidence->service.context = value.context_id;
  evidence->service.package.assign(value.package_id.begin(), value.package_id.end());
  evidence->source_packet_id = value.source_packet_id;
  evidence->version = value.version;
  evidence->mode = value.mode;
  evidence->route_generation = generation;
  evidence->observed_offset = value.input_offset;
  evidence->assets.reserve(value.asset_timing.size());
  for (const auto &asset : value.asset_timing) {
    AssetTiming copy;
    copy.asset.assign(asset.asset_id.begin(), asset.asset_id.end());
    copy.packet_id = asset.packet_id;
    copy.declared_timescale = asset.declared_timescale;
    copy.timestamps.reserve(asset.timestamps.size());
    for (const auto &timing : asset.timestamps)
      copy.timestamps.push_back({timing.sequence, timing.ntp});
    copy.extended_timestamps.reserve(asset.extended_timestamps.size());
    for (const auto &timing : asset.extended_timestamps) {
      MpuExtendedTimestamp extended;
      extended.sequence = timing.sequence;
      extended.pts_offset_type = timing.pts_offset_type;
      extended.leap_indicator = timing.leap_indicator;
      extended.decoding_time_offset = timing.decoding_time_offset;
      extended.uniform_pts_offsets = timing.uniform_pts_offsets;
      extended.dts_pts_offsets.assign(timing.dts_pts_offsets.begin(), timing.dts_pts_offsets.end());
      extended.pts_offsets.assign(timing.pts_offsets.begin(), timing.pts_offsets.end());
      copy.extended_timestamps.push_back(std::move(extended));
    }
    evidence->assets.push_back(std::move(copy));
  }
  auto next = updated_root(!previous || previous->route_generation != generation ? Change::route
                                                                                 : Change::clock);
  replace(next->mpt_evidence, std::move(evidence),
          [&](const auto &old) { return old->id.value == id.value; });
  current_ = std::move(next);
}

KirinoStatus Catalog::accept(const aribtlv::FlowBinding &value) {
  const auto result = api::boundary([&] {
    accept_flow(value);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT)
    route_issues_.record(value.context_id, value.input_offset, KIRINO_ACQUISITION_REASON_LIMIT);
  else if (result == KIRINO_OK)
    route_issues_.published(value.context_id);
  refresh_state();
  return result;
}

KirinoStatus Catalog::accept(const aribtlv::NtpObservation &value) {
  UdpFlow tuple;
  const auto result = api::boundary([&] {
    tuple = flow(value.flow);
    accept_ntp(value);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT)
    ntp_issues_.record(tuple, value.input_offset, KIRINO_ACQUISITION_REASON_LIMIT);
  else if (result == KIRINO_OK)
    ntp_issues_.published(tuple);
  refresh_state();
  return result;
}

KirinoStatus Catalog::accept(const aribtlv::MptSnapshot &value, KirinoServiceID id) {
  const auto result = api::boundary([&] {
    accept_mpt(value, id);
    return KIRINO_OK;
  });
  if (result == KIRINO_LIMIT)
    mpt_issues_.record(id.value, value.input_offset, KIRINO_ACQUISITION_REASON_LIMIT);
  else if (result == KIRINO_OK)
    mpt_issues_.published(id.value);
  refresh_state();
  return result;
}
} // namespace kirino::mmt
