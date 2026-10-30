// SPDX-License-Identifier: MPL-2.0
#include "parser.hpp"
#include "api/status_boundary.hpp"
#include "association.hpp"
#include "catalog.hpp"
#include "catalog/catalog_internal.hpp"
#include "storage.hpp"
#include <algorithm>
#include <aribtlv/demuxer.hpp>
#include <array>
#include <atomic>
#include <memory_resource>
#include <tuple>

namespace kirino::mmt {
namespace {
void require(KirinoStatus status) {
  if (status != KIRINO_OK)
    throw api::Error{status};
}

KirinoTime time(aribtlv::Timestamp value, uint64_t epoch) {
  if (!value.timescale || value.timescale > INT32_MAX)
    throw api::Error{KIRINO_INVALID_DATA};
  return {value.value, static_cast<int32_t>(value.timescale), epoch, true};
}

auto subtitle_fields(const aribtlv::SubtitleInfo &s) {
  return std::tie(s.tag, s.info_version, s.type, s.format, s.operation_mode, s.timing_mode,
                  s.display_mode, s.resolution, s.compression_type, s.start_mpu_sequence_number,
                  s.reference_start_ntp, s.reference_start_time_leap_indicator);
}

bool equivalent(const aribtlv::TrackInfo &a, const aribtlv::TrackInfo &b) {
  return a.context_id == b.context_id && a.packet_id == b.packet_id && a.asset_id == b.asset_id &&
         a.package_id == b.package_id && a.identifier_type == b.identifier_type &&
         a.asset_id_scheme == b.asset_id_scheme && a.kind == b.kind && a.codec == b.codec &&
         a.language == b.language && a.component_tag == b.component_tag &&
         a.timescale == b.timescale && a.audio == b.audio &&
         a.presentation_regions == b.presentation_regions &&
         a.subtitle.has_value() == b.subtitle.has_value() &&
         (!a.subtitle || subtitle_fields(*a.subtitle) == subtitle_fields(*b.subtitle));
}

KirinoAudioPresentationLayout audio_layout(aribtlv::AudioChannelLayout value) {
  switch (value) {
  case aribtlv::AudioChannelLayout::Unknown:
    return KIRINO_AUDIO_LAYOUT_UNKNOWN;
  case aribtlv::AudioChannelLayout::Mono:
    return KIRINO_AUDIO_MONO;
  case aribtlv::AudioChannelLayout::Stereo:
    return KIRINO_AUDIO_STEREO;
  case aribtlv::AudioChannelLayout::DualMono:
    return KIRINO_AUDIO_DUAL_MONO;
  case aribtlv::AudioChannelLayout::Channels5_1:
    return KIRINO_AUDIO_SURROUND_5_1;
  default:
    return KIRINO_AUDIO_LAYOUT_OTHER;
  }
}
} // namespace

struct Parser::Impl final : aribtlv::Sink {
  struct Row {
    aribtlv::TrackInfo track;
    std::shared_ptr<const TrackConfiguration> configuration;
  };

  Budget budget;
  std::shared_ptr<const Reservation> owner;
  std::shared_ptr<ParserStorage> storage;
  Catalog metadata;
  std::shared_ptr<catalog::Identities> identities;
  uint64_t observer;
  KirinoObservationID observation;
  Collection collection;
  std::atomic<bool> cancelled{false};
  KirinoStatus terminal = KIRINO_OK;
  bool finished = false, attached = false;
  std::optional<uint64_t> cursor;
  uint64_t decode_order = 0, next_configuration = 1, next_information = 1;
  std::pmr::vector<Row> rows;
  std::pmr::vector<std::shared_ptr<const Sample>> pending;
  Diagnostics diagnostics;
  std::unique_ptr<aribtlv::Demuxer> provider;

  static std::shared_ptr<ParserStorage> make_storage(Budget &budget) {
    constexpr auto overhead = sizeof(ParserStorage) + 512;
    const auto available = budget.available_bytes(StorageKind::parser);
    if (available < overhead + 256)
      throw api::Error{KIRINO_LIMIT};
    std::shared_ptr<ParserStorage> result;
    require(ParserStorage::create(budget, result, available - overhead));
    return result;
  }

  Impl(KirinoObservationID acquisition, std::shared_ptr<catalog::Identities> ids, uint64_t id,
       Budget shared, Collection mode, std::shared_ptr<const Reservation> lease)
      : budget(std::move(shared)), owner(std::move(lease)), storage(make_storage(budget)),
        metadata(acquisition, budget), identities(std::move(ids)), observer(id),
        observation(acquisition), collection(mode), rows(storage.get()), pending(storage.get()) {
    if (!identities || !observer || !observation.source.value || !observation.acquisition_epoch)
      throw api::Error{KIRINO_INVALID_DATA};
    identities->attach(observer);
    attached = true;
    try {
      require(identities->begin_mmt_observation(observer, observation));
      construct_provider();
    } catch (...) {
      identities->detach(observer);
      attached = false;
      throw;
    }
  }

  ~Impl() override {
    if (attached)
      identities->detach(observer);
  }

  void construct_provider() {
    aribtlv::Limits limits;
    limits.max_access_unit = budget.limits().max_payload_bytes;
    limits.max_ttml_sample = budget.limits().max_payload_bytes;
    limits.collect_application_resources = false;
    limits.collection_policy = collection == Collection::playback
                                   ? aribtlv::CollectionPolicy::Playback
                                   : aribtlv::CollectionPolicy::Information;
    provider = std::make_unique<aribtlv::Demuxer>(*this, limits, storage);
  }

  void check_cancelled() const {
    if (cancelled.load(std::memory_order_relaxed))
      throw api::Error{KIRINO_CANCELLED};
  }

  KirinoStatus fail(KirinoStatus status) {
    terminal = status;
    provider.reset();
    pending.clear();
    rows.clear();
    metadata.reset(observation);
    if (attached) {
      identities->detach(observer);
      attached = false;
    }
    return status;
  }

  template <class F> KirinoStatus operation(F &&function) {
    if (terminal != KIRINO_OK)
      return terminal;
    const auto result = api::boundary([&] {
      check_cancelled();
      function();
      check_cancelled();
      return KIRINO_OK;
    });
    return result == KIRINO_OK ? result : fail(result);
  }

  std::shared_ptr<const TrackConfiguration> configuration(const aribtlv::TrackInfo &track,
                                                          const catalog::MMTServiceKey &service) {
    TrackConfiguration::View view{};
    view.context_id = track.context_id;
    view.packet_id = track.packet_id;
    view.package = service.package;
    view.asset = track.asset_id;
    auto &d = view.description;
    catalog::MMTTrackKey key{service, {track.asset_id.begin(), track.asset_id.end()}};
    d.track = identities->mmt_track(observer, key).id;
    d.service = identities->mmt_service(observer, service);
    d.observation = observation;
    d.component_tag = track.component_tag;
    d.mmt_asset = AssetProvenance{track.identifier_type, track.asset_id_scheme};
    if (next_configuration == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
    d.revision = next_configuration++;
    if (!track.timescale || track.timescale > INT32_MAX)
      throw api::Error{KIRINO_INVALID_DATA};
    d.time_base_num = 1;
    d.time_base_den = static_cast<int32_t>(track.timescale);
    switch (track.codec) {
    case aribtlv::Codec::Hevc:
      d.codec = KIRINO_CODEC_HEVC;
      d.kind = KIRINO_MEDIA_VIDEO;
      d.framing = KIRINO_PAYLOAD_ANNEX_B;
      break;
    case aribtlv::Codec::AacLatm:
      d.codec = KIRINO_CODEC_AAC_LATM;
      d.kind = KIRINO_MEDIA_AUDIO;
      d.framing = KIRINO_PAYLOAD_AAC_LATM_LOAS;
      break;
    case aribtlv::Codec::Ttml:
      d.codec = KIRINO_CODEC_B62;
      d.kind = KIRINO_MEDIA_CAPTION;
      d.framing = KIRINO_PAYLOAD_B62_NATIVE;
      d.caption_format = KIRINO_CAPTION_FORMAT_B62;
      break;
    }
    if (track.audio) {
      d.audio.declared_layout = d.audio.layout = audio_layout(track.audio->channel_layout);
      d.audio.channels = aribtlv::audio_channel_count(track.audio->channel_layout);
      d.audio.sample_rate = track.audio->sample_rate;
      d.audio.has_main_component = true;
      d.audio.main_component = track.audio->main_component;
      d.audio.evidence = KIRINO_EVIDENCE_DECLARED;
      d.mmt_audio =
          AudioConfiguration{track.audio->stream_content,    track.audio->component_type,
                             track.audio->stream_type,       track.audio->simulcast_group_tag,
                             track.audio->es_multi_lingual,  track.audio->quality_indicator,
                             track.audio->sampling_rate_code};
    }
    if (track.subtitle) {
      const auto &s = *track.subtitle;
      d.subtitle = SubtitleConfiguration{s.tag,
                                         s.info_version,
                                         s.type,
                                         s.format,
                                         s.operation_mode,
                                         s.timing_mode,
                                         s.display_mode,
                                         s.resolution,
                                         s.compression_type,
                                         s.reference_start_time_leap_indicator,
                                         s.start_mpu_sequence_number,
                                         s.reference_start_ntp};
    }
    std::array<KirinoLanguageView, 2> languages{};
    size_t count = 0;
    if (track.language.size() == 3)
      std::copy_n(track.language.begin(), 3, languages[count++].code);
    if (track.audio && track.audio->secondary_language.size() == 3) {
      languages[count].secondary = true;
      std::copy_n(track.audio->secondary_language.begin(), 3, languages[count++].code);
    }
    view.languages = std::span(languages).first(count);
    std::shared_ptr<const TrackConfiguration> result;
    require(TrackConfiguration::copy(view, budget, result));
    return result;
  }

  std::shared_ptr<Inventory> prepare_inventory(size_t services, size_t tracks, size_t packages) {
    auto reservation =
        budget.reserve(StorageKind::catalog,
                       sizeof(Inventory) + 256 + packages + services * sizeof(Inventory::Service) +
                           tracks * sizeof(std::shared_ptr<const TrackConfiguration>));
    auto result = std::make_shared<Inventory>();
    result->reservation_ = std::move(reservation);
    if (next_information == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
    result->revision = next_information++;
    result->services.reserve(services);
    result->tracks.reserve(tracks);
    return result;
  }

  void onMptSnapshot(const aribtlv::MptSnapshot &snapshot) override {
    check_cancelled();
    const auto published = metadata.snapshot();
    const auto current = published ? published->inventory : nullptr;
    const auto generation = route_generation(published.get(), snapshot.context_id);
    const auto &limits = budget.limits();
    if (snapshot.package_id.empty() || snapshot.package_id.size() > limits.max_identity_bytes ||
        snapshot.tracks.size() > 256)
      throw api::Error{KIRINO_LIMIT};
    const auto matches = [&](const catalog::MMTServiceKey &key) {
      return key.context == snapshot.context_id &&
             key.package.size() == snapshot.package_id.size() &&
             std::equal(key.package.begin(), key.package.end(), snapshot.package_id.begin());
    };
    bool unchanged =
        current &&
        std::any_of(current->services.begin(), current->services.end(), [&](const auto &service) {
          return matches(service.transport) && service.mpt_acquired &&
                 service.mpt_source_packet == snapshot.source_packet_id &&
                 service.unsupported_assets == snapshot.unsupported_assets &&
                 service.mpt_route_generation == generation;
        });
    size_t compared = 0;
    for (const auto &row : rows)
      if (matches(row.configuration->data.transport.service)) {
        unchanged &= compared < snapshot.tracks.size() &&
                     row.track.track_id == snapshot.tracks[compared].track_id &&
                     equivalent(row.track, snapshot.tracks[compared]);
        ++compared;
      }
    if (unchanged && compared == snapshot.tracks.size()) {
      const auto service =
          std::find_if(current->services.begin(), current->services.end(),
                       [&](const auto &value) { return matches(value.transport); });
      const auto status = metadata.accept(snapshot, service->id);
      if (status != KIRINO_LIMIT)
        require(status);
      return;
    }
    size_t bytes = sizeof(catalog::MMTServiceKey) + 512 + snapshot.package_id.size();
    for (const auto &track : snapshot.tracks) {
      if (track.context_id != snapshot.context_id || track.package_id != snapshot.package_id ||
          !track.track_id)
        throw api::Error{KIRINO_INVALID_DATA};
      if (track.asset_id.size() > limits.max_identity_bytes - snapshot.package_id.size())
        throw api::Error{KIRINO_LIMIT};
      bytes += 2 * (sizeof(catalog::MMTTrackKey) + 128 + snapshot.package_id.size() +
                    track.asset_id.size());
    }
    auto transaction = budget.reserve(StorageKind::catalog, bytes);
    catalog::MMTServiceKey service{snapshot.context_id,
                                   {snapshot.package_id.begin(), snapshot.package_id.end()}};
    std::vector<catalog::MMTTrackKey> keys;
    keys.reserve(snapshot.tracks.size());
    for (const auto &track : snapshot.tracks)
      keys.push_back({service, {track.asset_id.begin(), track.asset_id.end()}});
    std::pmr::vector<Row> replacement(storage.get());
    replacement.reserve(snapshot.tracks.size());
    for (const auto &track : snapshot.tracks) {
      check_cancelled();
      auto old = std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
        return row.track.track_id == track.track_id &&
               row.configuration->data.transport.service == service && equivalent(row.track, track);
      });
      replacement.push_back({track, old == rows.end() ? nullptr : old->configuration});
    }
    size_t packages = service.package.size(), services = 1;
    if (current)
      for (const auto &old : current->services) {
        if (old.transport == service)
          continue;
        packages += old.transport.package.size();
        ++services;
      }
    size_t tracks = replacement.size();
    for (const auto &row : rows)
      tracks += row.configuration->data.transport.service != service;
    if (services > 64 || tracks > 256)
      throw api::Error{KIRINO_LIMIT};
    auto information = prepare_inventory(services, tracks, packages);
    require(identities->mpt(observer, observation, service, keys, snapshot.input_offset));
    for (auto &row : replacement)
      if (!row.configuration)
        row.configuration = configuration(row.track, service);
    std::pmr::vector<Row> updated(storage.get());
    updated.reserve(tracks);
    bool inserted = false;
    for (const auto &row : rows) {
      if (row.configuration->data.transport.service != service)
        updated.push_back(row);
      else if (!inserted) {
        updated.insert(updated.end(), replacement.begin(), replacement.end());
        inserted = true;
      }
    }
    if (!inserted)
      updated.insert(updated.end(), replacement.begin(), replacement.end());
    const auto service_id = identities->mmt_service(observer, service);
    Inventory::Service acquired{
        service,   service_id, true, snapshot.source_packet_id, snapshot.unsupported_assets,
        generation};
    inserted = false;
    if (current)
      for (const auto &old : current->services) {
        if (old.transport != service)
          information->services.push_back(old);
        else {
          information->services.push_back(acquired);
          inserted = true;
        }
      }
    if (!inserted)
      information->services.push_back(std::move(acquired));
    for (const auto &row : updated)
      information->tracks.push_back(row.configuration);
    metadata.publish_inventory(std::move(information));
    rows.swap(updated);
    const auto status = metadata.accept(snapshot, service_id);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onMhEitSection(const aribtlv::MhEitSection &section) override {
    check_cancelled();
    const auto status = metadata.accept(section);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onPackageListSnapshot(const aribtlv::PackageListSnapshot &snapshot) override {
    check_cancelled();
    if (snapshot.source_packet_id != 0)
      return;
    if (snapshot.packages.size() > 64)
      throw api::Error{KIRINO_LIMIT};
    const auto current = metadata.snapshot();
    const auto inventory = current ? current->inventory : nullptr;
    const auto same_bytes = [](const auto &a, const auto &b) {
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
    };
    bool known_context = false;
    if (current)
      for (const auto &old : current->rosters) {
        if (old->context_id != snapshot.context_id)
          continue;
        known_context = true;
        if (old->version == snapshot.version &&
            old->route_generation == route_generation(current.get(), snapshot.context_id) &&
            old->packages.size() == snapshot.packages.size() &&
            std::all_of(
                snapshot.packages.begin(), snapshot.packages.end(), [&](const auto &package) {
                  return std::any_of(old->packages.begin(), old->packages.end(),
                                     [&](const auto &location) {
                                       return same_bytes(location.package, package.package_id) &&
                                              location.type == package.location_type &&
                                              location.packet_id == package.packet_id &&
                                              same_bytes(location.bytes, package.location_bytes);
                                     });
                }))
          return;
      }
    if (!known_context && current && current->rosters.size() >= 64)
      throw api::Error{KIRINO_LIMIT};
    size_t bytes = sizeof(PackageRoster) + 512;
    for (const auto &package : snapshot.packages) {
      if (package.package_id.empty() ||
          package.package_id.size() > budget.limits().max_identity_bytes ||
          package.location_bytes.size() > budget.limits().max_identity_bytes)
        throw api::Error{KIRINO_LIMIT};
      bytes += sizeof(PackageRoster::Location) + sizeof(catalog::MMTPackageObservation) + 512 +
               4 * package.package_id.size() + package.location_bytes.size();
    }
    auto transaction = budget.reserve(StorageKind::catalog, bytes);
    std::vector<catalog::MMTPackageObservation> desired;
    desired.reserve(snapshot.packages.size());
    size_t services = 0, packages = 0;
    for (const auto &package : snapshot.packages) {
      if (package.location_type != 0 || !package.packet_id)
        continue;
      catalog::MMTServiceKey service{snapshot.context_id,
                                     {package.package_id.begin(), package.package_id.end()}};
      bool preserve = false;
      if (inventory)
        for (const auto &old : inventory->services)
          if (old.transport == service)
            preserve =
                old.mpt_acquired && package.packet_id && old.mpt_source_packet == package.packet_id;
      desired.push_back({std::move(service), preserve ? catalog::MMTTrackAcquisition::preserve
                                                      : catalog::MMTTrackAcquisition::await_mpt});
      packages += package.package_id.size();
      ++services;
    }
    if (inventory)
      for (const auto &old : inventory->services)
        if (old.transport.context != snapshot.context_id) {
          ++services;
          packages += old.transport.package.size();
        }
    if (services > 64)
      throw api::Error{KIRINO_LIMIT};
    std::shared_ptr<const PackageRoster> roster;
    {
      auto lease = budget.reserve(StorageKind::catalog, bytes);
      auto value = std::make_shared<PackageRoster>();
      value->reservation_ = std::move(lease);
      value->observation = observation;
      value->context_id = snapshot.context_id;
      value->source_packet_id = snapshot.source_packet_id;
      value->version = snapshot.version;
      value->observed_offset = snapshot.input_offset;
      value->packages.reserve(snapshot.packages.size());
      value->route_generation = route_generation(current.get(), snapshot.context_id);
      for (const auto &package : snapshot.packages)
        value->packages.push_back({{package.package_id.begin(), package.package_id.end()},
                                   package.location_type,
                                   {package.location_bytes.begin(), package.location_bytes.end()},
                                   package.packet_id});
      roster = std::move(value);
    }
    std::pmr::vector<Row> updated(storage.get());
    updated.reserve(rows.size());
    for (const auto &row : rows) {
      const auto &service = row.configuration->data.transport.service;
      if (service.context != snapshot.context_id ||
          std::any_of(desired.begin(), desired.end(), [&](const auto &entry) {
            return entry.service == service &&
                   entry.tracks == catalog::MMTTrackAcquisition::preserve;
          }))
        updated.push_back(row);
    }
    auto next = prepare_inventory(services, updated.size(), packages);
    const auto packet_for = [&](const catalog::MMTServiceKey &service) -> std::optional<uint16_t> {
      for (const auto &package : snapshot.packages)
        if (package.location_type == 0 && same_bytes(service.package, package.package_id))
          return package.packet_id;
      return {};
    };
    if (inventory)
      for (const auto &old : inventory->services) {
        if (old.transport.context != snapshot.context_id) {
          next->services.push_back(old);
          continue;
        }
        const auto position = std::find_if(desired.begin(), desired.end(), [&](const auto &entry) {
          return entry.service == old.transport;
        });
        if (position == desired.end())
          continue;
        auto value = old;
        if (position->tracks == catalog::MMTTrackAcquisition::await_mpt) {
          value.mpt_acquired = false;
          value.unsupported_assets = 0;
          value.mpt_route_generation = 0;
          value.mpt_source_packet = packet_for(value.transport);
        }
        next->services.push_back(std::move(value));
      }
    for (size_t i = 0; i < desired.size(); ++i)
      if (!inventory ||
          std::none_of(inventory->services.begin(), inventory->services.end(),
                       [&](const auto &old) { return old.transport == desired[i].service; }))
        next->services.push_back(
            {desired[i].service, {}, false, packet_for(desired[i].service), 0});
    for (const auto &row : updated)
      next->tracks.push_back(row.configuration);
    require(identities->package_list(observer, observation, snapshot.context_id, desired,
                                     snapshot.input_offset));
    for (auto &service : next->services)
      if (service.transport.context == snapshot.context_id)
        service.id = identities->mmt_service(observer, service.transport);
    metadata.publish_inventory(std::move(next), std::move(roster));
    rows.swap(updated);
  }

  void onMhSdtSnapshot(const aribtlv::MhSdtSnapshot &table) override {
    check_cancelled();
    const auto status = metadata.accept(table);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onFlowBinding(const aribtlv::FlowBinding &binding) override {
    check_cancelled();
    const UdpFlow tuple{binding.flow.ip_version, binding.flow.source, binding.flow.destination,
                        binding.flow.source_port, binding.flow.destination_port};
    const auto current = metadata.snapshot();
    const bool changed =
        current && std::any_of(current->flows.begin(), current->flows.end(), [&](const auto &old) {
          return old->context_id == binding.context_id && old->flow != tuple;
        });
    if (changed) {
      identities->invalidate_mmt_context(observer, binding.context_id);
      std::erase_if(rows,
                    [&](const auto &row) { return row.track.context_id == binding.context_id; });
      std::erase_if(pending, [&](const auto &sample) {
        return sample->configuration->data.transport.service.context == binding.context_id;
      });
    }
    require(metadata.accept(binding));
  }

  void onNtpObservation(const aribtlv::NtpObservation &observation) override {
    check_cancelled();
    const auto status = metadata.accept(observation);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onMhTot(const aribtlv::MhTotInfo &table) override {
    check_cancelled();
    const auto status = metadata.accept(table);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onService(const aribtlv::ServiceInfo &) override { check_cancelled(); }

  void onTrack(const aribtlv::TrackInfo &) override { check_cancelled(); }

  void onError(const aribtlv::Error &error) override {
    check_cancelled();
    auto *count = &diagnostics.malformed;
    switch (error.code) {
    case aribtlv::ErrorCode::MalformedInput:
      break;
    case aribtlv::ErrorCode::UnsupportedFeature:
      count = &diagnostics.unsupported;
      break;
    case aribtlv::ErrorCode::Discontinuity:
      count = &diagnostics.discontinuities;
      break;
    case aribtlv::ErrorCode::ResourceLimit:
      count = &diagnostics.resource_limits;
      break;
    }
    if (*count != UINT64_MAX)
      ++*count;
    if (!error.recoverable || error.code == aribtlv::ErrorCode::ResourceLimit)
      throw api::Error{error.code == aribtlv::ErrorCode::ResourceLimit ? KIRINO_LIMIT
                                                                       : KIRINO_INVALID_DATA};
  }

  void onAccessUnit(aribtlv::AccessUnit &&unit) override {
    check_cancelled();
    if (collection == Collection::information)
      return;
    auto row = std::find_if(rows.begin(), rows.end(),
                            [&](const auto &r) { return r.track.track_id == unit.track_id; });
    if (row == rows.end())
      return;
    if (pending.size() >= budget.limits().samples.objects ||
        unit.subtitle_resources.size() > budget.limits().max_subtitle_resources)
      throw api::Error{KIRINO_LIMIT};
    Sample::Header header{};
    header.observation = observation;
    header.track = row->configuration->data.description.track;
    header.configuration_revision = row->configuration->data.description.revision;
    header.epoch = observation.acquisition_epoch;
    header.pts = time(unit.pts, header.epoch);
    header.dts = time(unit.dts, header.epoch);
    if (decode_order == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
    header.decode_order = decode_order++;
    header.random_access = unit.random_access;
    header.discontinuity = unit.discontinuity;
    header.restart_candidate = unit.restart_offset;
    header.mpu_sequence_number = unit.mpu_sequence_number;
    header.subtitle_timing_mode = unit.subtitle_timing_mode;
    if (unit.source_ntp)
      header.source_ntp = time(*unit.source_ntp, header.epoch);
    if (unit.subtitle_reference_start_pts)
      header.subtitle_reference_start_pts = time(*unit.subtitle_reference_start_pts, header.epoch);
    std::pmr::vector<Sample::ResourceView> resources(storage.get());
    resources.reserve(unit.subtitle_resources.size());
    for (const auto &resource : unit.subtitle_resources)
      resources.push_back({resource.subsample_number, resource.data_type, resource.data});
    std::shared_ptr<const Sample> sample;
    require(Sample::copy(header, row->configuration, {unit.data, resources}, {}, budget, sample));
    pending.push_back(std::move(sample));
  }
};

Parser::Parser(KirinoObservationID observation, std::shared_ptr<catalog::Identities> identities,
               uint64_t observer, Budget budget, Collection collection) {
  auto owner = budget.reserve(StorageKind::parser, sizeof(Impl) + 256);
  impl_ = std::make_unique<Impl>(observation, std::move(identities), observer, std::move(budget),
                                 collection, std::move(owner));
}

Parser::~Parser() = default;

KirinoStatus Parser::feed(std::span<const uint8_t> bytes, uint64_t offset) {
  return impl_->operation([&] {
    if (impl_->finished || bytes.size() > UINT64_MAX - offset ||
        (impl_->cursor && *impl_->cursor != offset))
      throw api::Error{KIRINO_INVALID_DATA};
    if (!impl_->cursor && offset)
      impl_->provider->reposition({offset, false});
    constexpr size_t quantum = 1024;
    for (size_t i = 0; i < bytes.size(); i += std::min(quantum, bytes.size() - i)) {
      impl_->check_cancelled();
      const auto part = bytes.subspan(i, std::min(quantum, bytes.size() - i));
      impl_->provider->push(part.data(), part.size());
    }
    impl_->cursor = offset + bytes.size();
  });
}

KirinoStatus Parser::next(std::shared_ptr<const Sample> &out) {
  out.reset();
  const auto status = impl_->operation([] {});
  if (status != KIRINO_OK)
    return status;
  if (impl_->pending.empty())
    return impl_->finished ? KIRINO_END : KIRINO_AGAIN;
  out = std::move(impl_->pending.front());
  impl_->pending.erase(impl_->pending.begin());
  return KIRINO_OK;
}

KirinoStatus Parser::finish() {
  return impl_->operation([&] {
    if (impl_->finished)
      return;
    impl_->provider->flush();
    impl_->provider.reset();
    impl_->finished = true;
  });
}

KirinoStatus Parser::reset(KirinoObservationID observation) {
  if (observation.source.value != impl_->observation.source.value ||
      observation.acquisition_epoch <= impl_->observation.acquisition_epoch)
    return KIRINO_INVALID_DATA;
  impl_->provider.reset();
  impl_->pending.clear();
  impl_->rows.clear();
  impl_->metadata.reset(observation);
  impl_->cancelled.store(false, std::memory_order_relaxed);
  impl_->terminal = KIRINO_OK;
  impl_->finished = false;
  impl_->cursor.reset();
  impl_->observation = observation;
  impl_->decode_order = 0;
  impl_->diagnostics = {};
  const auto status = api::boundary([&] {
    if (!impl_->attached) {
      impl_->identities->attach(impl_->observer);
      impl_->attached = true;
    }
    require(impl_->identities->begin_mmt_observation(impl_->observer, observation));
    impl_->construct_provider();
    return KIRINO_OK;
  });
  return status == KIRINO_OK ? status : impl_->fail(status);
}

void Parser::cancel() noexcept { impl_->cancelled.store(true, std::memory_order_relaxed); }

std::shared_ptr<const Information> Parser::information() const {
  return impl_->terminal == KIRINO_OK && !impl_->cancelled.load(std::memory_order_relaxed)
             ? impl_->metadata.snapshot()
             : nullptr;
}

InformationState Parser::information_state() const { return impl_->metadata.state(); }

KirinoAcquisitionItem Parser::program_state(const ProgramSubject &subject) const {
  return impl_->metadata.program_state(subject);
}

Diagnostics Parser::diagnostics() const { return impl_->diagnostics; }
} // namespace kirino::mmt
