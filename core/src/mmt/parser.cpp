// SPDX-License-Identifier: MPL-2.0
#include "parser.hpp"
#include "api/status_boundary.hpp"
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
         a.kind == b.kind && a.codec == b.codec && a.language == b.language &&
         a.component_tag == b.component_tag && a.timescale == b.timescale && a.audio == b.audio &&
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
    const auto &limits = budget.limits();
    if (snapshot.package_id.empty() || snapshot.package_id.size() > limits.max_identity_bytes ||
        snapshot.tracks.size() > 256)
      throw api::Error{KIRINO_LIMIT};
    size_t bytes = sizeof(catalog::MMTServiceKey) + 512 + snapshot.package_id.size();
    for (const auto &track : snapshot.tracks) {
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
    std::pmr::vector<Row> updated(storage.get());
    updated.reserve(rows.size() + snapshot.tracks.size());
    for (const auto &row : rows)
      if (row.track.context_id != snapshot.context_id)
        updated.push_back(row);
    const auto first = updated.size();
    for (const auto &track : snapshot.tracks) {
      check_cancelled();
      auto old = std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
        return row.track.track_id == track.track_id &&
               row.configuration->data.transport.service == service && equivalent(row.track, track);
      });
      updated.push_back({track, old == rows.end() ? nullptr : old->configuration});
    }
    size_t packages = service.package.size(), services = 1;
    if (current)
      for (const auto &old : current->services) {
        if (old.transport.context == snapshot.context_id)
          continue;
        packages += old.transport.package.size();
        ++services;
      }
    if (services > 64 || updated.size() > 256)
      throw api::Error{KIRINO_LIMIT};
    auto information = prepare_inventory(services, updated.size(), packages);
    if (current &&
        std::any_of(current->services.begin(), current->services.end(), [&](const auto &old) {
          return old.transport.context == snapshot.context_id && old.transport != service;
        }))
      require(identities->retire_mmt_context(observer, observation, snapshot.context_id));
    require(identities->mpt(observer, observation, service, keys, snapshot.input_offset));
    for (size_t i = first; i < updated.size(); ++i)
      if (!updated[i].configuration)
        updated[i].configuration = configuration(updated[i].track, service);
    if (current)
      for (const auto &old : current->services)
        if (old.transport.context != snapshot.context_id)
          information->services.push_back(old);
    const auto service_id = identities->mmt_service(observer, service);
    information->services.push_back({std::move(service), service_id});
    for (const auto &row : updated)
      information->tracks.push_back(row.configuration);
    metadata.publish_inventory(std::move(information));
    rows.swap(updated);
  }

  void onMhEitSection(const aribtlv::MhEitSection &section) override {
    check_cancelled();
    const auto status = metadata.accept(section);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onMhSdtSnapshot(const aribtlv::MhSdtSnapshot &table) override {
    check_cancelled();
    const auto status = metadata.accept(table);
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

Diagnostics Parser::diagnostics() const { return impl_->diagnostics; }
} // namespace kirino::mmt
