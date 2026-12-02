// SPDX-License-Identifier: MPL-2.0
#include "parser.hpp"
#include "api/status_boundary.hpp"
#include "association.hpp"
#include "catalog.hpp"
#include "catalog/catalog_internal.hpp"
#include "clock.hpp"
#include "storage.hpp"
#include <algorithm>
#include <aribtlv/demuxer.hpp>
#include <array>
#include <atomic>
#include <bit>
#include <memory_resource>
#include <tuple>

namespace kirino::mmt {
namespace {
void require(KirinoStatus status) {
  if (status != KIRINO_OK)
    throw api::Error{status};
}

aribtlv::TransportContext provider_context(const ContextKey &context) {
  if (const auto cid = std::get_if<HcfbContext>(&context))
    return aribtlv::HcfbContext{cid->cid};
  const auto &flow = std::get<OrdinaryUdpContext>(context).flow;
  return aribtlv::OrdinaryUdpContext{aribtlv::UdpFlow{
      flow.ip_version, flow.source, flow.destination, flow.source_port, flow.destination_port}};
}

bool same_declaration(const aribtlv::ProductApplicationRoute &a,
                      const aribtlv::ProductApplicationRoute &b) noexcept {
  return a.ait_packet_id == b.ait_packet_id && a.dt_message_flag == b.dt_message_flag &&
         a.dt_packet_id == b.dt_packet_id && a.document_resolution == b.document_resolution &&
         a.event_route_count == b.event_route_count && a.event_routes == b.event_routes;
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
  return a.context == b.context && a.packet_id == b.packet_id && a.asset_id == b.asset_id &&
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
  struct ActualMpt {
    std::shared_ptr<const Reservation> reservation;
    catalog::MMTServiceKey service;
    uint16_t packet = 0;
    uint64_t offset = 0, generation = 0;
    size_t unsupported = 0;
    aribtlv::storage::Vector<aribtlv::TrackInfo> tracks;
  };

  struct ApplicationMpt {
    uint8_t version;
    std::optional<aribtlv::ProductApplicationRoute> declaration;
    std::optional<aribtlv::ProductApplicationDataSelection> data;
    uint64_t completion_offset = 0;
  };

  struct Slot {
    std::shared_ptr<const ActualMpt> fact;
    bool current = true;
    std::optional<ApplicationMpt> application;

    const ActualMpt *operator->() const { return fact.get(); }

    const ActualMpt *get() const { return fact.get(); }
  };

  using Bank = std::pmr::vector<Slot>;

  struct Row {
    std::shared_ptr<const ActualMpt> actual;
    size_t index = 0;
    std::shared_ptr<const TrackConfiguration> configuration;
    Clock::TrackState clock;
    std::weak_ptr<const aribtlv::UsedMpuDeclaration> provider_declaration;
    std::shared_ptr<const UsedMpuDeclaration> declaration;

    const aribtlv::TrackInfo &track() const { return actual->tracks[index]; }
  };

  struct HeaderReceipt {
    ContextKey context{};
    uint64_t begin = 0;
  };

  struct RestartHistory {
    RestartReceipt first{}, latest{};
    std::optional<RestartReceipt> previous;
  };

  Budget budget;
  std::shared_ptr<const Reservation> owner;
  std::shared_ptr<ParserStorage> storage;
  std::pmr::vector<HeaderReceipt> header_receipts;
  std::pmr::vector<RestartHistory> restart_receipts;
  Catalog metadata;
  std::shared_ptr<catalog::Identities> identities;
  uint64_t observer;
  KirinoObservationID observation;
  Collection collection;
  std::optional<selection::Intent> selection;
  StorageAdmission admission;
  std::shared_ptr<const Reservation> selection_key_owner;
  std::optional<catalog::MMTServiceKey> selection_key;
  KirinoServiceSelectionInfo selected{};
  KirinoServiceID automatic_service{};
  bool selection_retired = false;
  std::atomic<bool> cancelled{false};
  KirinoStatus terminal = KIRINO_OK;
  bool finished = false, attached = false;
  std::optional<uint64_t> cursor;
  uint64_t decode_order = 0, next_configuration = 1, next_information = 1;
  // Inventory updates that removed or replaced an A/V track configuration.
  uint64_t configuration_changes = 0;
  // Media times count from the first acquisition. A later acquisition (after a
  // reset for seeking) restarts its native ticks at zero, so it is shifted by
  // the difference between its absolute-clock origin and the first one.
  std::optional<int64_t> timeline_origin_us, acquisition_shift_us;
  Bank bank;

  struct ObservationPins {
    std::shared_ptr<const Inventory> inventory;
    uint64_t remaining = 0;
  } observation_pins;

  std::pmr::vector<Row> rows;
  std::pmr::vector<std::shared_ptr<const Sample>> pending;
  Diagnostics diagnostics;
  Clock clock;
  std::unique_ptr<aribtlv::Demuxer> provider;
  ApplicationSink *application_sink = nullptr;
  KirinoServiceID application_service{};
  std::optional<ApplicationRoute> application_route;
  std::optional<uint8_t> ait_version;
  std::array<std::optional<uint8_t>, 10> event_versions{};
  uint64_t active_data_generation = 0;

  static std::shared_ptr<ParserStorage> make_storage(Budget &budget) {
    std::shared_ptr<ParserStorage> result;
    require(ParserStorage::create(budget, result));
    return result;
  }

  Impl(KirinoObservationID acquisition, std::shared_ptr<catalog::Identities> ids, uint64_t id,
       Budget shared, Collection mode, std::optional<selection::Intent> intent,
       StorageAdmission admit, std::shared_ptr<const Reservation> lease)
      : budget(std::move(shared)), owner(std::move(lease)), storage(make_storage(budget)),
        header_receipts(storage.get()), restart_receipts(storage.get()),
        metadata(acquisition, budget), identities(std::move(ids)), observer(id),
        observation(acquisition), collection(mode), selection(std::move(intent)),
        admission(std::move(admit)), bank(metadata.workspace().get()), rows(storage.get()),
        pending(storage.get()) {
    if (!identities || !observer || !observation.source.value || !observation.acquisition_epoch)
      throw api::Error{KIRINO_INVALID_DATA};
    if (selection) {
      if (std::holds_alternative<selection::TSSid>(*selection))
        throw api::Error{KIRINO_UNSUPPORTED};
      if (const auto *canonical = std::get_if<selection::Canonical>(&*selection)) {
        if (canonical->value.source.value != observation.source.value)
          throw api::Error{KIRINO_SOURCE_CHANGED};
        const auto maximum = budget.limits().max_identity_bytes;
        selection_key_owner = budget.reserve(StorageKind::catalog, maximum);
        selection_key = identities->mmt_service_key(canonical->value, maximum);
        if (!selection_key)
          throw api::Error{KIRINO_UNSUPPORTED};
      }
    }
    resolve_selection();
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

  template <class T> void remember_receipt(std::pmr::vector<T> &receipts, T receipt) {
    if (receipts.size() == 64)
      return;
    const auto status = api::boundary([&] {
      receipts.push_back(std::move(receipt));
      return KIRINO_OK;
    });
    if (status != KIRINO_LIMIT && status != KIRINO_NO_MEMORY)
      require(status);
  }

  void construct_provider() {
    header_receipts.clear();
    restart_receipts.clear();
    aribtlv::Limits limits;
    limits.max_access_unit = budget.limits().max_payload_bytes;
    limits.max_ttml_sample = budget.limits().max_payload_bytes;
    limits.collect_application_resources = false;
    limits.rate_limit_error_callbacks = false;
    limits.collection_policy = collection == Collection::playback
                                   ? aribtlv::CollectionPolicy::Playback
                                   : aribtlv::CollectionPolicy::Information;
    provider = std::make_unique<aribtlv::Demuxer>(*this, limits, storage);
    if (application_sink)
      provider->setApplicationSignalling(true, std::nullopt);
  }

  void publish_application_route(std::optional<ApplicationRoute> next,
                                 const aribtlv::ProductApplicationDataSelection *data = nullptr) {
    const bool same_ait = application_route && next && application_route->same_ait_source(*next);
    if (!same_ait && (application_route || next)) {
      ait_version.reset();
      if (provider) {
        provider->setApplicationSignalling(application_sink != nullptr, std::nullopt);
        if (next)
          provider->setApplicationSignalling(
              true, aribtlv::ApplicationSignallingSource{provider_context(next->context),
                                                         next->ait_packet});
      }
    }
    const auto generation = data && next && next->dt_packet ? data->mpt_generation : 0;
    if (provider && (active_data_generation != generation || (!same_ait && generation))) {
      provider->setApplicationData(std::nullopt);
      active_data_generation = 0;
      if (generation) {
        const auto status = api::boundary([&] {
          const auto payloads = application_sink->application_data_storage();
          aribtlv::storage::Scope allocation(payloads);
          return provider->setApplicationData(*data, payloads) ? KIRINO_OK : KIRINO_INVALID_DATA;
        });
        if (status == KIRINO_OK)
          active_data_generation = generation;
      }
    }
    if (next && next->dt_packet) {
      if (active_data_generation)
        next->data_generation = active_data_generation;
      else
        next->dt_packet.reset();
    }
    if (application_route == next)
      return;
    if (!application_route || !next || !application_route->same_ait_source(*next) ||
        application_route->event_route_count != next->event_route_count ||
        application_route->event_routes != next->event_routes)
      event_versions.fill(std::nullopt);
    application_route = std::move(next);
    if (application_sink)
      application_sink->on_application_route(application_route);
  }

  void refresh_application_route() {
    if (!application_sink)
      return;
    std::optional<ApplicationRoute> next;
    const aribtlv::ProductApplicationDataSelection *data = nullptr;
    const auto current = metadata.snapshot();
    if (current && current->inventory) {
      const auto &services = current->inventory->services;
      const auto evidence = [&](const Inventory::Service &service) -> const ApplicationMpt * {
        if (!service.mpt_acquired)
          return nullptr;
        const auto slot = std::find_if(bank.begin(), bank.end(), [&](const auto &entry) {
          return entry.current && entry->service == service.transport &&
                 service.mpt_source_packet == entry->packet &&
                 enriched(entry->generation,
                          route_generation(current.get(), service.transport.context));
        });
        if (slot == bank.end() || !slot->application || !slot->application->declaration)
          return nullptr;
        return &*slot->application;
      };
      const auto service = std::find_if(services.begin(), services.end(), [&](const auto &entry) {
        return entry.id.value == application_service.value;
      });
      if (service != services.end())
        if (const auto app = evidence(*service)) {
          const bool shared_ait =
              std::any_of(services.begin(), services.end(), [&](const auto &other) {
                if (&other == &*service || other.transport.context != service->transport.context)
                  return false;
                const auto route = evidence(other);
                return route &&
                       route->declaration->ait_packet_id == app->declaration->ait_packet_id;
              });
          if (!shared_ait) {
            const auto &route = *app->declaration;
            next = ApplicationRoute{service->id,
                                    service->transport.context,
                                    route_generation(current.get(), service->transport.context),
                                    route.ait_packet_id,
                                    route.dt_message_flag,
                                    route.dt_packet_id,
                                    route.document_resolution};
            next->mpt_packet = *service->mpt_source_packet;
            next->completion_offset = app->completion_offset;
            next->event_route_count = route.event_route_count;
            for (size_t i = 0; i < route.event_route_count; ++i) {
              next->event_routes[i] = {route.event_routes[i].tag, route.event_routes[i].packet_id};
              // A packet shared by different services cannot prove which one sent the event.
              for (const auto &other : services) {
                if (other.id.value == service->id.value ||
                    other.transport.context != service->transport.context)
                  continue;
                if (const auto candidate = evidence(other))
                  for (size_t j = 0; j < candidate->declaration->event_route_count; ++j)
                    if (candidate->declaration->event_routes[j].packet_id ==
                        route.event_routes[i].packet_id)
                      next->event_routes[i].packet = 0;
              }
            }
            if (app->data)
              data = &*app->data;
          }
        }
    }
    publish_application_route(std::move(next), data);
  }

  void set_application_sink(ApplicationSink *sink, KirinoServiceID service) noexcept {
    if (!service.value || service.source.value != observation.source.value)
      sink = nullptr;
    if (sink == application_sink && (!sink || service.value == application_service.value))
      return;
    application_sink = nullptr;
    publish_application_route(std::nullopt);
    for (auto &slot : bank)
      slot.application.reset();
    application_sink = sink;
    application_service = sink ? service : KirinoServiceID{};
    if (provider)
      provider->setApplicationSignalling(sink != nullptr, std::nullopt);
    if (sink)
      sink->on_application_route(std::nullopt);
    if (sink) {
      const auto root = metadata.snapshot();
      const NtpObservation *latest = nullptr;
      if (root)
        for (const auto &n : root->ntp)
          if (!latest || n->observed_offset > latest->observed_offset)
            latest = n.get();
      if (latest)
        sink->on_application_ntp(latest);
    }
  }

  void onSignallingMessage(aribtlv::SignallingMessage &&message) override {
    check_cancelled();
    if (!application_route || !application_sink ||
        message.packet_id != application_route->ait_packet ||
        from_provider(message.context) != application_route->context)
      return;
    auto table = parse_mh_ait(message.data);
    // Both a repeat and conflicting bytes for the same wire version leave
    // the previously accepted control information in force.
    if (!table)
      return;
    table->completion_offset = message.input_end_offset;
    if (ait_version == table->version) {
      application_sink->on_mh_ait_repeat(*table, message.data);
      return;
    }
    if (application_sink->on_mh_ait(*table, message.data))
      ait_version = table->version;
    else
      ait_version.reset();
  }

  void onLayoutConfiguration(const aribtlv::LayoutConfiguration &layout) override {
    if (application_sink && application_route &&
        from_provider(layout.context) == application_route->context &&
        layout.source_packet_id == application_route->mpt_packet)
      application_sink->on_layout(layout);
  }

  template <class T> std::optional<size_t> event_route(const T &event, uint8_t version) const {
    if (!application_sink || !application_route || !event.current_next || event.section_number ||
        event.last_section_number || from_provider(event.context) != application_route->context)
      return {};
    for (size_t i = 0; i < application_route->event_route_count; ++i)
      if (application_route->event_routes[i].packet &&
          application_route->event_routes[i].packet == event.source_packet_id &&
          event_versions[i] != version)
        return i;
    return {};
  }

  void onStreamEvent(const aribtlv::StreamEvent &event) override {
    if (event.data_event_id != 0xf)
      return;
    if (event.npt_reference_message) {
      if (event.message_group_id != 0xfff || !event.utc_reference || !event.npt_reference)
        return;
    } else if (event.message_group_id != 1 || event.message_type != 1 ||
               event.private_data.size() > 1024)
      return;
    if (const auto index = event_route(event, event.table_version))
      if (application_sink->on_stream_event(event, application_route->event_routes[*index].tag))
        event_versions[*index] = event.table_version;
  }

  void onViewerParticipationNotification(
      const aribtlv::ViewerParticipationNotification &viewer) override {
    if (viewer.data_event_id != 0xf || viewer.message_group_id != 0xf00)
      return;
    if (const auto index = event_route(viewer, viewer.version))
      if (application_sink->on_viewer(viewer, application_route->event_routes[*index].tag))
        event_versions[*index] = viewer.version;
  }

  bool accepts_application_data(const aribtlv::TransportContext &context,
                                std::optional<uint64_t> generation) const {
    return application_sink && application_route && active_data_generation &&
           generation == active_data_generation &&
           from_provider(context) == application_route->context;
  }

  void onDataDirectoryTable(const aribtlv::DataDirectoryTable &table) override {
    if (accepts_application_data(table.context, table.product_data_generation))
      application_sink->on_data_directory(table, table.section_size);
  }

  void onDataAssetManagementTable(const aribtlv::DataAssetManagementTable &table) override {
    if (accepts_application_data(table.context, table.product_data_generation))
      application_sink->on_data_management(table, table.section_size);
  }

  void onDataUnit(aribtlv::DataUnit &&unit) override {
    if (accepts_application_data(unit.context, unit.product_data_generation))
      application_sink->on_data_unit(std::move(unit));
  }

  void onApplicationDataLoss(const aribtlv::ApplicationDataLoss &loss) override {
    if (!accepts_application_data(loss.context, loss.product_data_generation))
      return;
    const bool retired = loss.reason == aribtlv::ApplicationDataLossReason::RouteRetired;
    if (retired) {
      active_data_generation = 0;
      for (auto &slot : bank) {
        if (slot.application && slot.application->data &&
            slot.application->data->mpt_generation == loss.product_data_generation)
          slot.application->data.reset();
      }
    }
    application_sink->on_application_data_loss(retired ? KIRINO_OK : KIRINO_LIMIT);
  }

  void onInputResynchronized(uint64_t) override {
    if (!application_sink)
      return;
    publish_application_route(std::nullopt);
    for (auto &slot : bank)
      slot.application.reset();
  }

  void check_cancelled() const {
    if (cancelled.load(std::memory_order_relaxed))
      throw api::Error{KIRINO_CANCELLED};
  }

  bool selected_sample(const Sample &sample) const {
    return !selection || (selected.acquisition.state == KIRINO_ACQUISITION_AVAILABLE &&
                          sample.configuration->data.description.service.value ==
                              selected.selected_service.value);
  }

  void resolve_selection() {
    selected = {
        {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE}, {}, observation};
    if (!selection)
      return;
    const auto root = metadata.snapshot();
    const auto inventory = root ? root->inventory : nullptr;
    if (std::holds_alternative<selection::Automatic>(*selection) &&
        collection == Collection::information) {
      if (inventory && !inventory->services.empty())
        selected.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
      return;
    }
    KirinoServiceID target = automatic_service;
    if (const auto *canonical = std::get_if<selection::Canonical>(&*selection))
      target = canonical->value;
    if (selection_retired) {
      selected.acquisition = {KIRINO_ACQUISITION_STALE, 0};
      return;
    }
    if (selection_key && root && omitted_pin(*root, bank, *selection_key)) {
      selection_retired = true;
      selected.acquisition = {KIRINO_ACQUISITION_STALE, 0};
      return;
    }
    const bool member =
        inventory &&
        std::any_of(inventory->services.begin(), inventory->services.end(),
                    [&](const auto &service) { return service.id.value == target.value; });
    if (std::holds_alternative<selection::Automatic>(*selection) && !member && inventory) {
      automatic_service = {};
      for (const auto &service : inventory->services) {
        if (!service.mpt_acquired)
          continue;
        const bool playable =
            std::any_of(inventory->tracks.begin(), inventory->tracks.end(), [&](const auto &track) {
              const auto &description = track->data.description;
              return description.service.value == service.id.value &&
                     (description.kind == KIRINO_MEDIA_VIDEO ||
                      description.kind == KIRINO_MEDIA_AUDIO);
            });
        if (playable) {
          automatic_service = service.id;
          break;
        }
      }
      target = automatic_service;
    } else if (std::holds_alternative<selection::Canonical>(*selection) && !member &&
               identities->service_transport(target) != KIRINO_TRANSPORT_MMT) {
      selection_retired = true;
      selected.acquisition = {KIRINO_ACQUISITION_STALE, 0};
      return;
    }
    if (inventory)
      for (const auto &service : inventory->services)
        if (service.id.value == target.value && service.mpt_acquired) {
          selected.acquisition = {KIRINO_ACQUISITION_AVAILABLE, 0};
          selected.selected_service = service.id;
          return;
        }
  }

  KirinoStatus fail(KirinoStatus status) {
    terminal = status;
    selected = {{KIRINO_ACQUISITION_STALE, status == KIRINO_LIMIT
                                               ? uint32_t(KIRINO_ACQUISITION_REASON_LIMIT)
                                               : uint32_t(KIRINO_ACQUISITION_REASON_INVALID)},
                {},
                observation};
    publish_application_route(std::nullopt);
    provider.reset();
    pending.clear();
    rows.clear();
    bank.clear();
    observation_pins = {};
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
                                                          const catalog::MMTServiceKey &service,
                                                          KirinoServiceID service_id,
                                                          KirinoTrackID track_id) {
    TrackConfiguration::View view{};
    view.context = from_provider(track.context);
    view.packet_id = track.packet_id;
    view.package = service.package;
    view.asset = track.asset_id;
    auto &d = view.description;
    d.track = track_id;
    d.service = service_id;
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
          AudioConfiguration{track.audio->stream_content,     track.audio->component_type,
                             track.audio->stream_type,        track.audio->simulcast_group_tag,
                             track.audio->es_multi_lingual,   track.audio->quality_indicator,
                             track.audio->sampling_rate_code, track.audio->component_tag};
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
      // ARIB STD-B60 Version 1.14-E1 Table 9-4: 0 closed caption, 1 superimposition.
      d.caption_plane = s.type == 0   ? KIRINO_CAPTION_PLANE_CAPTION
                        : s.type == 1 ? KIRINO_CAPTION_PLANE_SUPERIMPOSE
                                      : KIRINO_CAPTION_PLANE_UNKNOWN;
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
    std::pmr::vector<PresentationRegion> regions(storage.get());
    regions.reserve(track.presentation_regions.size());
    for (const auto &region : track.presentation_regions)
      regions.push_back({region.mpu_sequence_number, region.layout_number, region.region_number});
    view.presentation_regions = regions;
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

  const UdpFlow *flow(const Information &root, const ContextKey &context) const noexcept {
    for (const auto &binding : root.flows)
      if (binding->context == context)
        return &binding->flow;
    return nullptr;
  }

  static bool enriched(uint64_t receipt, uint64_t current) noexcept {
    return receipt == current || (!receipt && current == 1);
  }

  bool current_roster(const Information &root, const PackageRoster &roster) const noexcept {
    return enriched(roster.route_generation, route_generation(&root, roster.context));
  }

  const ActualMpt *actual(const Bank &facts, const ContextKey &context,
                          const auto &package) const noexcept {
    for (const auto &fact : facts)
      if (fact.current && fact->service.context == context &&
          fact->service.package.size() == package.size() &&
          std::equal(package.begin(), package.end(), fact->service.package.begin()))
        return fact.get();
    return nullptr;
  }

  bool matches(const Information &root, const PackageRoster::Location &location,
               PackageTarget target, const ActualMpt &fact) const noexcept {
    return target.found && !target.ambiguous && target.context == fact.service.context &&
           target.packet == fact.packet && location.package == fact.service.package &&
           enriched(fact.generation, route_generation(&root, target.context)) &&
           (location.type == 0 ||
            (fact.generation && fact.generation == route_generation(&root, target.context)));
  }

  size_t roster_bytes(const PackageRoster &roster) const {
    size_t bytes = sizeof(PackageRoster) + 256;
    for (const auto *locations : {&roster.packages, &roster.retired})
      for (const auto &location : *locations)
        bytes += sizeof(PackageRoster::Location) + location.package.size() + location.bytes.size();
    return bytes;
  }

  std::shared_ptr<PackageRoster> copy_roster(const PackageRoster &roster) {
    auto lease = budget.reserve(StorageKind::catalog, roster_bytes(roster));
    auto result = std::make_shared<PackageRoster>(roster);
    result->reservation_ = std::move(lease);
    return result;
  }

  void resolve_contributions(Information &root, const Bank &facts) {
    for (auto &roster : root.rosters) {
      if (!current_roster(root, *roster))
        continue;
      std::shared_ptr<PackageRoster> replacement;
      if (!roster->source_flow && !roster->route_generation &&
          route_generation(&root, roster->context) == 1) {
        replacement = copy_roster(*roster);
        replacement->source_flow = *flow(root, roster->context);
        for (auto &location : replacement->retired)
          if (location.type == 0 && !location.domain)
            location.domain = replacement->source_flow;
      }
      for (size_t i = 0; i < roster->packages.size(); ++i) {
        const auto &location = roster->packages[i];
        const auto target = package_target(root, *roster, location);
        if (!target.found || target.ambiguous)
          continue;
        const PackageRoster::Location::Target resolved{target.context, target.packet};
        if (location.retained_target == resolved)
          continue;
        if (location.retained_target && location.retained_target->context != target.context) {
          const auto fact = actual(facts, target.context, location.package);
          if (!fact || !matches(root, location, target, *fact))
            continue;
        }
        if (!replacement)
          replacement = copy_roster(*roster);
        replacement->packages[i].retained_target = resolved;
      }
      if (replacement)
        roster = std::move(replacement);
    }
  }

  struct Membership {
    catalog::MMTServiceKey service;
    const ActualMpt *proof = nullptr;
    std::optional<uint16_t> packet;
    std::vector<catalog::MMTTrackKey> tracks;
  };

  bool contributes(const Information &root, const ActualMpt &fact) const noexcept {
    for (const auto &roster : root.rosters)
      for (const auto &location : roster->packages) {
        if (location.package != fact.service.package)
          continue;
        if ((location.retained_target &&
             location.retained_target->context == fact.service.context) ||
            location_matches(*roster, location, fact.service.context,
                             flow(root, fact.service.context)))
          return true;
      }
    return false;
  }

  bool omitted_pin(const Information &root, const Bank &facts,
                   const catalog::MMTServiceKey &service) const noexcept {
    for (const auto &roster : root.rosters) {
      if (roster->context != service.context || !current_roster(root, *roster))
        continue;
      for (const auto &location : roster->packages) {
        if (location.package != service.package)
          continue;
        const auto target = package_target(root, *roster, location);
        if (!target.found || target.ambiguous || target.context == service.context)
          return false;
        const auto fact = actual(facts, target.context, location.package);
        if (!fact || !matches(root, location, target, *fact))
          return false;
      }
      return true;
    }
    return false;
  }

  void admit_subjects(const Information &root, const Bank &facts,
                      std::span<const Membership> memberships) const {
    struct Key {
      ContextKey context;
      std::span<const uint8_t> package;
    };

    struct Selector {
      const PackageRoster *source = nullptr;
      const PackageRoster::Location *location = nullptr;
    };

    std::array<Key, 64> keys;
    std::array<Selector, 64> selectors;
    size_t subjects = 0, unresolved = 0, tracks = 0;
    const auto key = [&](const ContextKey &context, std::span<const uint8_t> package) {
      for (size_t i = 0; i < subjects; ++i)
        if (keys[i].context == context && std::ranges::equal(keys[i].package, package))
          return;
      if (subjects + unresolved == 64)
        throw api::Error{KIRINO_LIMIT};
      keys[subjects++] = {context, package};
    };
    for (const auto &fact : facts) {
      key(fact->service.context, fact->service.package);
      tracks += fact->tracks.size();
    }
    for (const auto &member : memberships)
      key(member.service.context, member.service.package);
    if (tracks > 256)
      throw api::Error{KIRINO_LIMIT};
    for (const auto &roster : root.rosters)
      for (const auto *locations : {&roster->packages, &roster->retired})
        for (const auto &location : *locations) {
          if (location.retained_target &&
              (locations == &roster->packages ||
               location_matches(*roster, location, location.retained_target->context,
                                flow(root, location.retained_target->context)))) {
            key(location.retained_target->context, location.package);
            continue;
          }
          bool duplicate = false;
          for (size_t i = 0; i < unresolved; ++i) {
            const auto &old = selectors[i];
            duplicate |= same_location(location, *old.location) &&
                         (location.type != 0 || (roster->context == old.source->context &&
                                                 location.domain == old.location->domain &&
                                                 roster->source_flow == old.source->source_flow));
          }
          if (duplicate)
            continue;
          if (subjects + unresolved == 64)
            throw api::Error{KIRINO_LIMIT};
          selectors[unresolved++] = {roster.get(), &location};
        }
  }

  void reconcile(std::shared_ptr<Information> root, Bank facts) {
    const auto previous = metadata.snapshot();
    resolve_contributions(*root, facts);
    if (previous)
      std::erase_if(facts, [&](const auto &fact) {
        return contributes(*previous, *fact.fact) && !contributes(*root, *fact.fact);
      });
    size_t selectors = 0;
    for (const auto &roster : root->rosters)
      selectors += roster->packages.size() + roster->retired.size();
    const auto maximum_memberships =
        std::min<size_t>(64, facts.size() + selectors + std::popcount(observation_pins.remaining));
    size_t scratch_bytes =
        512 + maximum_memberships * (sizeof(Membership) + sizeof(catalog::MMTDesiredService));
    for (const auto &fact : facts) {
      scratch_bytes += 2 * fact->service.package.size();
      for (const auto &track : fact->tracks)
        scratch_bytes +=
            sizeof(catalog::MMTTrackKey) + track.asset_id.size() + fact->service.package.size();
    }
    for (const auto &roster : root->rosters)
      for (const auto &location : roster->packages)
        scratch_bytes += 2 * location.package.size();
    if (observation_pins.inventory)
      for (size_t i = 0; i < observation_pins.inventory->services.size(); ++i)
        if (observation_pins.remaining & (UINT64_C(1) << i))
          scratch_bytes += 2 * observation_pins.inventory->services[i].transport.package.size();
    auto scratch = budget.reserve(StorageKind::catalog, scratch_bytes);
    std::vector<Membership> memberships;
    memberships.reserve(maximum_memberships);
    const auto member = [&](const catalog::MMTServiceKey &key) -> Membership & {
      const auto found = std::find_if(memberships.begin(), memberships.end(),
                                      [&](const auto &entry) { return entry.service == key; });
      if (found != memberships.end())
        return *found;
      if (memberships.size() == 64)
        throw api::Error{KIRINO_LIMIT};
      memberships.push_back({key, nullptr, {}, {}});
      return memberships.back();
    };
    for (const auto &roster : root->rosters)
      for (const auto &location : roster->packages) {
        if (!location.retained_target)
          continue;
        const auto retained = *location.retained_target;
        auto &entry = member({retained.context, location.package});
        if (!entry.proof)
          entry.packet = retained.packet_id;
        if (!current_roster(*root, *roster))
          continue;
        const auto target = package_target(*root, *roster, location);
        const auto fact = actual(facts, retained.context, location.package);
        if (fact && matches(*root, location, target, *fact) && target.context == retained.context &&
            target.packet == retained.packet_id) {
          entry.proof = fact;
          entry.packet = fact->packet;
        }
      }
    for (const auto &fact : facts) {
      bool governed = contributes(*root, *fact.fact);
      const auto tuple = flow(*root, fact->service.context);
      for (const auto &roster : root->rosters) {
        if (roster->context == fact->service.context &&
            (!roster->source_flow || (tuple && *tuple == *roster->source_flow)))
          governed = true;
        for (const auto *locations : {&roster->packages, &roster->retired})
          for (const auto &location : *locations)
            if (location.package == fact->service.package &&
                location_matches(*roster, location, fact->service.context, tuple))
              governed = true;
      }
      const bool owned =
          root->inventory &&
          std::any_of(root->inventory->services.begin(), root->inventory->services.end(),
                      [&](const auto &entry) { return entry.transport == fact->service; });
      const bool contributed = previous && contributes(*previous, *fact.fact);
      if (!governed && (fact.current || (owned && !contributed))) {
        auto &entry = member(fact->service);
        entry.packet = fact->packet;
        if (fact.current &&
            enriched(fact->generation, route_generation(root.get(), fact->service.context)))
          entry.proof = fact.get();
      }
    }
    auto remaining_pins = observation_pins.remaining;
    if (observation_pins.inventory)
      for (size_t i = 0; i < observation_pins.inventory->services.size(); ++i) {
        const auto bit = UINT64_C(1) << i;
        if (!(remaining_pins & bit))
          continue;
        const auto &service = observation_pins.inventory->services[i].transport;
        if (std::any_of(memberships.begin(), memberships.end(),
                        [&](const auto &entry) { return entry.service == service; }) ||
            omitted_pin(*root, facts, service))
          remaining_pins &= ~bit;
        else
          member(service);
      }
    admit_subjects(*root, facts, memberships);
    if (previous && previous->inventory) {
      size_t position = 0;
      for (const auto &old : previous->inventory->services) {
        const auto found =
            std::find_if(memberships.begin() + position, memberships.end(),
                         [&](const auto &entry) { return entry.service == old.transport; });
        const auto proof = found == memberships.end() ? nullptr : found->proof;
        if (application_sink && old.mpt_acquired &&
            (!proof || proof->packet != old.mpt_source_packet ||
             proof->generation != old.mpt_route_generation)) {
          // The media inventory can re-prove a retained MPT if the roster returns to its
          // earlier packet. Application signalling needs a fresh MPT receipt in that case.
          for (auto &slot : facts)
            if (slot.application && slot->service == old.transport &&
                slot->packet == old.mpt_source_packet &&
                slot->generation == old.mpt_route_generation)
              slot.application.reset();
        }
        if (found != memberships.end())
          std::rotate(memberships.begin() + position++, found, found + 1);
      }
      std::erase_if(facts, [&](const auto &fact) {
        return std::any_of(previous->inventory->services.begin(),
                           previous->inventory->services.end(),
                           [&](const auto &old) { return old.transport == fact->service; }) &&
               std::none_of(memberships.begin(), memberships.end(),
                            [&](const auto &entry) { return entry.service == fact->service; });
      });
    }
    std::vector<catalog::MMTDesiredService> desired;
    desired.reserve(memberships.size());
    size_t packages = 0, tracks = 0;
    for (auto &entry : memberships) {
      packages += entry.service.package.size();
      if (entry.proof) {
        tracks += entry.proof->tracks.size();
        entry.tracks.reserve(entry.proof->tracks.size());
        for (const auto &track : entry.proof->tracks)
          entry.tracks.push_back({entry.service, {track.asset_id.begin(), track.asset_id.end()}});
      }
      desired.push_back({entry.service, entry.proof ? std::optional(catalog::MMTMptProof{
                                                          entry.tracks, entry.proof->offset})
                                                    : std::nullopt});
    }
    auto inventory = prepare_inventory(memberships.size(), tracks, packages);
    std::pmr::vector<Row> updated(storage.get());
    updated.reserve(tracks);
    std::unique_ptr<catalog::Identities::PreparedMMTInventory> prepared;
    require(identities->prepare_mmt_inventory(observer, observation, desired, prepared));
    for (const auto &entry : memberships) {
      const auto service = prepared->service(entry.service);
      inventory->services.push_back({entry.service, service, bool(entry.proof), entry.packet,
                                     entry.proof ? entry.proof->unsupported : 0,
                                     entry.proof ? entry.proof->generation : 0});
      if (!entry.proof)
        continue;
      const auto owner = std::find_if(facts.begin(), facts.end(),
                                      [&](const auto &fact) { return fact.get() == entry.proof; });
      for (size_t i = 0; i < entry.proof->tracks.size(); ++i) {
        const auto &track = entry.proof->tracks[i];
        const auto id = prepared->track(entry.tracks[i]).id;
        const auto old = std::find_if(rows.begin(), rows.end(), [&](const auto &row) {
          return row.configuration->data.description.track.value == id.value;
        });
        auto config = old != rows.end() && equivalent(old->track(), track)
                          ? old->configuration
                          : configuration(track, entry.service, service, id);
        inventory->tracks.push_back(config);
        updated.push_back({owner->fact, i, std::move(config),
                           old == rows.end() ? Clock::TrackState{} : old->clock,
                           old == rows.end() ? std::weak_ptr<const aribtlv::UsedMpuDeclaration>{}
                                             : old->provider_declaration,
                           old == rows.end() ? nullptr : old->declaration});
      }
    }
    metadata.stage_inventory(*root, std::move(inventory));
    const bool unchanged =
        previous && root->inventory == previous->inventory && root->rosters == previous->rosters;
    const auto av = [](const Row &row) {
      const auto kind = row.configuration->data.description.kind;
      return kind == KIRINO_MEDIA_VIDEO || kind == KIRINO_MEDIA_AUDIO;
    };
    const bool configuration_changed = std::any_of(rows.begin(), rows.end(), [&](const Row &old) {
      if (!av(old))
        return false;
      const auto next = std::find_if(updated.begin(), updated.end(), [&](const auto &row) {
        return row.configuration->data.description.track.value ==
               old.configuration->data.description.track.value;
      });
      return next == updated.end() || next->configuration != old.configuration;
    });
    if (configuration_changed && configuration_changes == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
    // A track leaving the inventory ends only its own timing state while
    // another A/V track continues the timeline. When none continues, as when
    // another encoder replaces every asset, the removed tracks retire the
    // clock so the new tracks start a new native epoch. Route and context loss
    // below still retire it.
    const bool av_continues = std::any_of(rows.begin(), rows.end(), [&](const Row &old) {
      return av(old) && std::any_of(updated.begin(), updated.end(), [&](const auto &row) {
               return row.configuration->data.description.track.value ==
                      old.configuration->data.description.track.value;
             });
    });
    if (!av_continues)
      for (const auto &old : rows)
        if (std::none_of(updated.begin(), updated.end(), [&](const auto &row) {
              return row.configuration->data.description.track.value ==
                     old.configuration->data.description.track.value;
            }))
          require(clock.retire(old.clock));
    prepared->commit();
    if (configuration_changed)
      ++configuration_changes;
    bank.swap(facts);
    rows.swap(updated);
    observation_pins.remaining = remaining_pins;
    if (!remaining_pins)
      observation_pins.inventory.reset();
    std::erase_if(pending, [&](const auto &sample) {
      return std::none_of(rows.begin(), rows.end(), [&](const auto &row) {
        return row.configuration->data.description.track.value == sample->header.track.value;
      });
    });
    if (!unchanged)
      metadata.commit_membership(std::move(root));
    prepared.reset();
    if (selection && std::holds_alternative<selection::Canonical>(*selection) && previous &&
        previous->inventory) {
      const auto target = std::get<selection::Canonical>(*selection).value;
      const auto current = metadata.snapshot();
      const bool was_member =
          std::any_of(previous->inventory->services.begin(), previous->inventory->services.end(),
                      [&](const auto &service) { return service.id.value == target.value; });
      const bool is_member =
          current && current->inventory &&
          std::any_of(current->inventory->services.begin(), current->inventory->services.end(),
                      [&](const auto &service) { return service.id.value == target.value; });
      selection_retired |= was_member && !is_member;
    }
    resolve_selection();
    std::erase_if(pending, [&](const auto &sample) { return !selected_sample(*sample); });
  }

  void onMptSnapshot(const aribtlv::MptSnapshot &snapshot) override {
    const auto context = from_provider(snapshot.context);
    check_cancelled();
    const auto published = metadata.snapshot();
    const auto generation = route_generation(published.get(), context);
    const auto &limits = budget.limits();
    if (snapshot.package_id.empty() || snapshot.package_id.size() > limits.max_identity_bytes ||
        snapshot.tracks.size() > 256)
      throw api::Error{KIRINO_LIMIT};
    const auto matches_package = [&](const catalog::MMTServiceKey &key) {
      return key.context == context && std::ranges::equal(key.package, snapshot.package_id);
    };
    const auto find_slot = [&] {
      return std::find_if(bank.begin(), bank.end(),
                          [&](const auto &fact) { return matches_package(fact->service); });
    };
    const auto old = find_slot();
    const bool same_mpt_source = old != bank.end() && old->current &&
                                 (*old)->generation == generation &&
                                 (*old)->packet == snapshot.source_packet_id;
    const bool unchanged = same_mpt_source && (*old)->unsupported == snapshot.unsupported_assets &&
                           (*old)->tracks.size() == snapshot.tracks.size() &&
                           std::equal((*old)->tracks.begin(), (*old)->tracks.end(),
                                      snapshot.tracks.begin(), [&](const auto &a, const auto &b) {
                                        return a.track_id == b.track_id && equivalent(a, b);
                                      });
    if (!unchanged) {
      auto lease = budget.reserve(StorageKind::catalog,
                                  sizeof(ActualMpt) + 256 + snapshot.package_id.size());
      aribtlv::storage::Scope scope(metadata.workspace());
      auto fact = std::make_shared<ActualMpt>();
      fact->reservation = std::move(lease);
      fact->service = {context, {snapshot.package_id.begin(), snapshot.package_id.end()}};
      fact->packet = snapshot.source_packet_id;
      fact->offset = snapshot.input_offset;
      fact->generation = generation;
      fact->unsupported = snapshot.unsupported_assets;
      for (const auto &track : snapshot.tracks) {
        if (track.context != snapshot.context || track.package_id != snapshot.package_id ||
            !track.track_id || track.asset_id.empty())
          throw api::Error{KIRINO_INVALID_DATA};
        if (track.asset_id.size() > limits.max_identity_bytes - snapshot.package_id.size())
          throw api::Error{KIRINO_LIMIT};
      }
      fact->tracks = snapshot.tracks;
      Bank facts(bank, metadata.workspace().get());
      if (old == bank.end())
        facts.push_back({std::move(fact), true, std::nullopt});
      else
        facts[old - bank.begin()] = {std::move(fact), true,
                                     same_mpt_source ? old->application : std::nullopt};
      reconcile(metadata.prepare_membership(), std::move(facts));
    }
    const auto current = metadata.snapshot();
    if (current && current->inventory)
      for (const auto &service : current->inventory->services) {
        if (!service.mpt_acquired || !matches_package(service.transport))
          continue;
        // The provider can report an MPT before a foreign PLT has authorized its
        // route. Only a receipt on the currently proven packet can arm MH-AIT.
        if (application_sink && service.mpt_source_packet == snapshot.source_packet_id &&
            service.mpt_route_generation == generation) {
          const auto slot = unchanged ? old : find_slot();
          if (slot != bank.end()) {
            if (!slot->application || slot->application->version != snapshot.version)
              slot->application = ApplicationMpt{snapshot.version,
                                                 snapshot.product_application_route,
                                                 {},
                                                 snapshot.input_range.end};
            auto &app = *slot->application;
            if (service.id.value == application_service.value &&
                snapshot.product_data_mpt_generation && app.declaration &&
                app.declaration->dt_packet_id && snapshot.product_application_route &&
                same_declaration(*app.declaration, *snapshot.product_application_route)) {
              if (app.data && app.data->assets == snapshot.data_assets) {
                app.data->mpt_generation = *snapshot.product_data_mpt_generation;
              } else if (!app.data) {
                (void)api::boundary([&] {
                  aribtlv::storage::Scope allocation(application_sink->application_data_storage());
                  app.data = aribtlv::ProductApplicationDataSelection{
                      {snapshot.context, *app.declaration->dt_packet_id},
                      *snapshot.product_data_mpt_generation,
                      snapshot.data_assets};
                  return KIRINO_OK;
                });
              }
            }
          }
        }
        refresh_application_route();
        if (application_sink && application_route &&
            service.id.value == application_service.value &&
            application_route->context == context &&
            application_route->mpt_packet == snapshot.source_packet_id &&
            snapshot.product_application_route) {
          const auto slot = find_slot();
          if (slot != bank.end() && slot->application && slot->application->declaration &&
              same_declaration(*slot->application->declaration,
                               *snapshot.product_application_route))
            application_sink->on_application_route_repeat(*application_route,
                                                          snapshot.input_range.end);
        }
        const auto status = metadata.accept(snapshot, service.id);
        if (status != KIRINO_LIMIT)
          require(status);
        const auto header = std::find_if(header_receipts.begin(), header_receipts.end(),
                                         [&](const auto &r) { return r.context == context; });
        if (header != header_receipts.end() && header->begin <= snapshot.input_range.begin) {
          auto receipt =
              std::find_if(restart_receipts.begin(), restart_receipts.end(), [&](const auto &r) {
                return r.latest.service.value == service.id.value;
              });
          const RestartReceipt next{service.id,
                                    context,
                                    header->begin,
                                    generation,
                                    {snapshot.input_range.begin, snapshot.input_range.end}};
          if (receipt == restart_receipts.end()) {
            remember_receipt(restart_receipts, RestartHistory{next, next, std::nullopt});
          } else if (receipt->latest.route_generation != generation ||
                     receipt->latest.context != context) {
            *receipt = {next, next, std::nullopt};
          } else {
            receipt->previous = receipt->latest;
            receipt->latest = next;
          }
        }
        return;
      }
    refresh_application_route();
  }

  void onMhEitSection(const aribtlv::MhEitSection &section) override {
    check_cancelled();
    const auto status = metadata.accept(section);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  static bool same_location(const PackageRoster::Location &a, const PackageRoster::Location &b) {
    return a.package == b.package && a.type == b.type && a.packet_id == b.packet_id &&
           a.bytes == b.bytes;
  }

  void onPackageListSnapshot(const aribtlv::PackageListSnapshot &snapshot) override {
    const auto context = from_provider(snapshot.context);
    check_cancelled();
    if (snapshot.source_packet_id != 0)
      return;
    if (snapshot.packages.size() > 64)
      throw api::Error{KIRINO_LIMIT};
    const auto current = metadata.snapshot();
    const auto same_bytes = [](const auto &a, const auto &b) {
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
    };
    std::shared_ptr<const PackageRoster> previous;
    if (current)
      for (const auto &old : current->rosters)
        if (old->context == context && old->source_packet_id == snapshot.source_packet_id)
          previous = old;
    if (previous && previous->version == snapshot.version &&
        previous->route_generation == route_generation(current.get(), context) &&
        previous->packages.size() == snapshot.packages.size() &&
        std::all_of(snapshot.packages.begin(), snapshot.packages.end(), [&](const auto &package) {
          return std::any_of(previous->packages.begin(), previous->packages.end(),
                             [&](const auto &location) {
                               return same_bytes(location.package, package.package_id) &&
                                      location.type == package.location_type &&
                                      location.packet_id == package.packet_id &&
                                      same_bytes(location.bytes, package.location_bytes);
                             });
        }))
      return;
    if (!previous && current && current->rosters.size() >= 64)
      throw api::Error{KIRINO_LIMIT};
    size_t bytes = sizeof(PackageRoster) + 256;
    if (previous)
      bytes += roster_bytes(*previous);
    for (const auto &package : snapshot.packages) {
      if (package.package_id.empty() ||
          package.package_id.size() > budget.limits().max_identity_bytes ||
          package.location_bytes.size() > budget.limits().max_identity_bytes)
        throw api::Error{KIRINO_LIMIT};
      bytes += sizeof(PackageRoster::Location) + package.package_id.size() +
               package.location_bytes.size();
    }
    auto lease = budget.reserve(StorageKind::catalog, bytes);
    auto roster = std::make_shared<PackageRoster>();
    roster->reservation_ = std::move(lease);
    roster->observation = observation;
    roster->context = context;
    roster->source_packet_id = snapshot.source_packet_id;
    roster->version = snapshot.version;
    roster->observed_offset = snapshot.input_offset;
    roster->route_generation = route_generation(current.get(), context);
    if (current)
      if (const auto tuple = flow(*current, context))
        roster->source_flow = *tuple;
    roster->packages.reserve(snapshot.packages.size());
    for (const auto &package : snapshot.packages) {
      PackageRoster::Location location{
          {package.package_id.begin(), package.package_id.end()},
          package.location_type,
          {package.location_bytes.begin(), package.location_bytes.end()},
          package.packet_id};
      if (std::any_of(roster->packages.begin(), roster->packages.end(),
                      [&](const auto &old) { return same_location(old, location); }))
        continue;
      if (previous)
        for (const auto &old : previous->packages)
          if (old.package == location.package) {
            location.retained_target = old.retained_target;
            break;
          }
      roster->packages.push_back(std::move(location));
    }
    if (previous) {
      roster->retired.reserve(previous->retired.size() + previous->packages.size());
      const auto remember = [&](const PackageRoster::Location &location) {
        const auto domain = location.domain ? location.domain : previous->source_flow;
        if (std::any_of(roster->packages.begin(), roster->packages.end(), [&](const auto &live) {
              return same_location(live, location) &&
                     (location.type != 0 || domain == roster->source_flow);
            }))
          return;
        if (std::any_of(roster->retired.begin(), roster->retired.end(), [&](const auto &old) {
              return same_location(old, location) && (location.type != 0 || old.domain == domain);
            }))
          return;
        roster->retired.push_back(location);
        if (!roster->retired.back().retired_offset)
          roster->retired.back().retired_offset = snapshot.input_offset;
        if (location.type == 0)
          roster->retired.back().domain = domain;
      };
      for (const auto &old : previous->retired)
        remember(old);
      for (const auto &old : previous->packages)
        remember(old);
    }
    auto root = metadata.prepare_membership();
    const auto found =
        std::find_if(root->rosters.begin(), root->rosters.end(), [&](const auto &old) {
          return old->context == context && old->source_packet_id == snapshot.source_packet_id;
        });
    if (found == root->rosters.end())
      root->rosters.push_back(std::move(roster));
    else
      *found = std::move(roster);
    reconcile(std::move(root), Bank(bank, metadata.workspace().get()));
    refresh_application_route();
  }

  void onMhSdtSnapshot(const aribtlv::MhSdtSnapshot &table) override {
    check_cancelled();
    const auto status = metadata.accept(table);
    if (status != KIRINO_LIMIT)
      require(status);
  }

  void onFlowBinding(const aribtlv::FlowBinding &binding) override {
    const auto context = from_provider(binding.context);
    check_cancelled();
    const auto tuple = from_provider(binding.flow);
    const auto current = metadata.snapshot();
    const bool changed =
        current && std::any_of(current->flows.begin(), current->flows.end(), [&](const auto &old) {
          return old->context == context && old->flow != tuple;
        });
    if (changed) {
      identities->invalidate_mmt_context(observer, context);
      const auto affected = [&](const catalog::MMTServiceKey &service) {
        if (service.context == context)
          return true;
        bool dependent = false, independent = false;
        for (const auto &roster : current->rosters)
          for (const auto &location : roster->packages) {
            if (!location.retained_target || location.retained_target->context != service.context ||
                location.package != service.package)
              continue;
            if (roster->context == context)
              dependent = true;
            else if (current_roster(*current, *roster)) {
              const auto target = package_target(*current, *roster, location);
              const auto fact = actual(bank, service.context, service.package);
              independent |= fact && matches(*current, location, target, *fact);
            }
          }
        return dependent && !independent;
      };
      for (const auto &row : rows)
        if (affected(row.configuration->data.transport.service)) {
          require(clock.retire(row.clock));
          identities->invalidate_mmt_service(observer, row.configuration->data.transport.service);
        }
      std::erase_if(rows, [&](const auto &row) {
        return affected(row.configuration->data.transport.service);
      });
      std::erase_if(pending, [&](const auto &sample) {
        return affected(sample->configuration->data.transport.service);
      });
      for (auto &slot : bank)
        if (slot->service.context == context)
          slot.current = false;
    }
    require(metadata.accept(binding));
    const bool added = !current || !flow(*current, context);
    if (changed || (added && !metadata.snapshot()->rosters.empty()))
      reconcile(metadata.prepare_membership(), Bank(bank, metadata.workspace().get()));
    if (changed || added)
      refresh_application_route();
    if (!binding.compressed_mode || *binding.compressed_mode == 0x20 ||
        *binding.compressed_mode == 0x60) {
      auto receipt = std::find_if(header_receipts.begin(), header_receipts.end(),
                                  [&](const auto &r) { return r.context == context; });
      if (receipt == header_receipts.end())
        remember_receipt(header_receipts, HeaderReceipt{context, binding.input_offset});
      else
        *receipt = {context, binding.input_offset};
    }
  }

  void onNtpObservation(const aribtlv::NtpObservation &observation) override {
    check_cancelled();
    const auto status = metadata.accept(observation);
    if (application_sink) {
      const auto root = metadata.snapshot();
      if (status == KIRINO_OK && root) {
        for (const auto &n : root->ntp)
          if (n->observed_offset == observation.input_offset) {
            application_sink->on_application_ntp(n.get());
            break;
          }
      } else
        application_sink->on_application_ntp(nullptr);
    }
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
    case aribtlv::ErrorCode::InitialTrack:
      count = &diagnostics.initial_tracks;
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
                            [&](const auto &r) { return r.track().track_id == unit.track_id; });
    if (row == rows.end())
      return;
    if (selection &&
        (selected.acquisition.state != KIRINO_ACQUISITION_AVAILABLE ||
         row->configuration->data.description.service.value != selected.selected_service.value))
      return;
    if (pending.size() >=
            std::min(budget.limits().max_pending_samples, budget.limits().samples.objects) ||
        unit.subtitle_resources.size() > budget.limits().max_subtitle_resources)
      throw api::Error{KIRINO_LIMIT};
    if (admission) {
      const auto kind = row->configuration->data.description.kind;
      size_t resource_bytes = 0, borrowed_resources = 0;
      auto add = [](size_t &total, size_t bytes) {
        if (bytes > SIZE_MAX - total)
          throw api::Error{KIRINO_LIMIT};
        total += bytes;
      };
      for (const auto &resource : unit.subtitle_resources) {
        add(resource_bytes, resource.data.size());
        add(borrowed_resources, resource.data.capacity());
      }
      const auto cost =
          Sample::storage_cost(unit.data.size(), unit.subtitle_resources.size(), resource_bytes);
      CompressedStorage projected{kind, cost.bytes, 1};
      add(projected.bytes, row->configuration->storage_bytes());
      add(projected.bytes, sizeof(aribtlv::AccessUnit));
      add(projected.bytes, unit.data.capacity());
      add(projected.bytes, borrowed_resources);
      if (unit.subtitle_resources.capacity() > SIZE_MAX / sizeof(aribtlv::SubtitleResource))
        throw api::Error{KIRINO_LIMIT};
      add(projected.bytes, unit.subtitle_resources.capacity() * sizeof(aribtlv::SubtitleResource));
      if (unit.subtitle_resources.size() > SIZE_MAX / sizeof(Sample::ResourceView))
        throw api::Error{KIRINO_LIMIT};
      add(projected.bytes, unit.subtitle_resources.size() * sizeof(Sample::ResourceView));
      for (const auto &sample : pending) {
        if (sample->configuration->data.description.kind != kind)
          continue;
        add(projected.bytes, sample->storage_bytes());
        add(projected.bytes, sample->configuration->storage_bytes());
        ++projected.objects;
      }
      if (admission(projected) != KIRINO_OK)
        throw api::Error{KIRINO_LIMIT};
    }
    Sample::Header header{};
    header.observation = observation;
    header.track = row->configuration->data.description.track;
    header.configuration_revision = row->configuration->data.description.revision;
    header.epoch = observation.acquisition_epoch;
    header.pts = time(unit.pts, header.epoch);
    header.dts = time(unit.dts, header.epoch);
    if (unit.source_timing && !acquisition_shift_us) {
      const auto &source = *unit.source_timing;
      SourceTiming timing{};
      timing.ntp = source.ntp;
      timing.dts_offset = source.dts_offset;
      timing.timescale = source.timescale;
      timing.applied_leap_correction = source.applied_leap_correction;
      if (const auto point = native_decode_point(timing);
          point && point->timescale && header.dts.valid && header.dts.timescale > 0) {
        // Wide arithmetic: descriptor ticks and timescales are wire values. An
        // origin outside int64 microseconds is not seeded at all.
        using Wide = __int128;
        const auto seconds = Wide(point->ntp >> 32);
        const auto fraction = Wide(((point->ntp & 0xffffffffu) * 1000000u) >> 32);
        const auto origin = seconds * 1000000 + fraction +
                            Wide(point->ticks) * 1000000 / point->timescale -
                            Wide(header.dts.value) * 1000000 / header.dts.timescale;
        const auto base = timeline_origin_us ? Wide(*timeline_origin_us) : origin;
        if (origin >= INT64_MIN && origin <= INT64_MAX && origin - base >= INT64_MIN &&
            origin - base <= INT64_MAX) {
          if (!timeline_origin_us)
            timeline_origin_us = int64_t(origin);
          acquisition_shift_us = int64_t(origin - base);
        }
      }
    }
    const auto shift = [&](KirinoTime &t) {
      if (!t.valid || !acquisition_shift_us || !*acquisition_shift_us)
        return;
      const auto value =
          __int128(t.value) + __int128(*acquisition_shift_us) * t.timescale / 1000000;
      if (t.timescale <= 0 || value < INT64_MIN || value > INT64_MAX)
        t.valid = false;
      else
        t.value = int64_t(value);
    };
    shift(header.pts);
    shift(header.dts);
    if (decode_order == UINT64_MAX)
      throw api::Error{KIRINO_LIMIT};
    header.decode_order = decode_order++;
    header.random_access = unit.random_access;
    header.discontinuity_reason = static_cast<DiscontinuityReason>(unit.discontinuity_reason);
    header.continuity_loss_offset = unit.continuity_loss_offset;
    header.malformed_count = diagnostics.malformed;
    header.discontinuity_count = diagnostics.discontinuities;
    header.configuration_changes = configuration_changes;
    header.discontinuity = unit.discontinuity;
    header.restart_candidate = unit.restart_offset;
    header.input_range = Range{unit.input_range.begin, unit.input_range.end};
    header.parse_dependency_end = unit.parse_dependency_end;
    if (unit.source_timing) {
      const auto &source = *unit.source_timing;
      header.source_timing = SourceTiming{
          source.ntp,
          source.pts_offset,
          source.dts_offset,
          source.timescale,
          source.access_unit_index,
          source.leap_indicator,
          source.applied_leap_correction,
          {{source.timestamp_receipt.range.begin, source.timestamp_receipt.range.end},
           source.timestamp_receipt.source_packet_id,
           source.timestamp_receipt.table_version},
          {{source.extended_timestamp_receipt.range.begin,
            source.extended_timestamp_receipt.range.end},
           source.extended_timestamp_receipt.source_packet_id,
           source.extended_timestamp_receipt.table_version},
          source.sample_number,
          source.index_from_sample_number,
          source.mpu_head ? std::optional<Range>{{source.mpu_head->begin, source.mpu_head->end}}
                          : std::nullopt,
          source.ordinal_qualified,
          source.initial_media_head,
          {},
          false};
      auto &timing = *header.source_timing;
      timing.declaration_limited = source.declaration_limited;
      if (source.declaration) {
        try {
          if (row->provider_declaration.lock() != source.declaration) {
            const auto &used = *source.declaration;
            const auto &e = used.extended;
            auto reservation = budget.reserve(
                StorageKind::index,
                sizeof(UsedMpuDeclaration) + 256 +
                    (e.dts_pts_offsets.size() + e.pts_offsets.size()) * sizeof(uint16_t));
            auto owned = std::make_shared<UsedMpuDeclaration>();
            owned->reservation = std::move(reservation);
            owned->value = {used.timescale,
                            {used.timestamp.sequence, used.timestamp.ntp},
                            {e.sequence,
                             e.pts_offset_type,
                             e.leap_indicator,
                             e.decoding_time_offset,
                             {e.dts_pts_offsets.begin(), e.dts_pts_offsets.end()},
                             {e.pts_offsets.begin(), e.pts_offsets.end()},
                             e.uniform_pts_offsets}};
            owned->timestamp_receipt = timing.timestamp_receipt;
            owned->extended_timestamp_receipt = timing.extended_timestamp_receipt;
            owned->route_generation = route_generation(
                metadata.snapshot().get(), row->configuration->data.transport.service.context);
            row->declaration = std::move(owned);
            row->provider_declaration = source.declaration;
          }
          timing.declaration = row->declaration;
        } catch (const api::Error &error) {
          if (error.status != KIRINO_LIMIT)
            throw;
          timing.declaration_limited = true;
        } catch (const std::bad_alloc &) {
          timing.declaration_limited = true;
        }
      }
    }
    if (header.source_timing && header.source_timing->ordinal_qualified && timeline_origin_us) {
      // The provider's acquisition-relative ticks have already been rounded.
      // Map the original used descriptor coordinate once, identically for the
      // first parser and readers that continue its timeline.
      const auto map = [&](KirinoTime &time, std::optional<SourcePoint> point) {
        if (!point)
          return;
        const auto ticks = timeline_ticks(*point, *timeline_origin_us, time.timescale);
        if (ticks) {
          time.value = *ticks;
          time.valid = true;
        } else
          time.valid = false;
      };
      map(header.pts, native_presentation_point(*header.source_timing));
      map(header.dts, native_decode_point(*header.source_timing));
    }
    header.mpu_sequence_number = unit.mpu_sequence_number;
    header.subtitle_timing_mode = unit.subtitle_timing_mode;
    if (unit.source_ntp)
      header.source_ntp = time(*unit.source_ntp, header.epoch);
    if (unit.subtitle_reference_start_pts) {
      header.subtitle_reference_start_pts = time(*unit.subtitle_reference_start_pts, header.epoch);
      shift(*header.subtitle_reference_start_pts);
    }
    require(clock.observe(row->clock, row->configuration->data.description, header));
    std::pmr::vector<Sample::ResourceView> resources(storage.get());
    resources.reserve(unit.subtitle_resources.size());
    for (const auto &resource : unit.subtitle_resources)
      resources.push_back({resource.subsample_number, resource.data_type, resource.data});
    std::shared_ptr<const Sample> sample;
    require(Sample::copy(header, row->configuration, {unit.data, resources}, budget, sample));
    pending.push_back(std::move(sample));
  }
};

Parser::Parser(KirinoObservationID observation, std::shared_ptr<catalog::Identities> identities,
               uint64_t observer, Budget budget, Collection collection,
               std::optional<selection::Intent> selection, StorageAdmission admission) {
  auto owner = budget.reserve(StorageKind::parser, sizeof(Impl) + 256);
  impl_ = std::make_unique<Impl>(observation, std::move(identities), observer, std::move(budget),
                                 collection, std::move(selection), std::move(admission),
                                 std::move(owner));
}

Parser::~Parser() = default;

std::optional<RestartReceipt> Parser::restart_receipt(KirinoServiceID service,
                                                      uint64_t dependencies_begin) const noexcept {
  const auto end = impl_->restart_receipts.end();
  const auto found = std::find_if(impl_->restart_receipts.begin(), end, [&](const auto &r) {
    return r.latest.service.value == service.value;
  });
  if (found == end)
    return std::nullopt;
  std::optional<RestartReceipt> selected;
  const auto consider = [&](const RestartReceipt &receipt) {
    if (receipt.header_begin <= dependencies_begin &&
        receipt.mpt_range.begin <= dependencies_begin &&
        (!selected || std::tie(receipt.header_begin, receipt.mpt_range.begin) >
                          std::tie(selected->header_begin, selected->mpt_range.begin)))
      selected = receipt;
  };
  consider(found->first);
  if (found->previous)
    consider(*found->previous);
  consider(found->latest);
  return selected;
}

void Parser::set_application_sink(ApplicationSink *sink, KirinoServiceID service) noexcept {
  impl_->set_application_sink(sink, service);
}

void Parser::set_information_sink(InformationSink *sink) noexcept {
  impl_->metadata.set_sink(sink);
}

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
      if (impl_->application_sink)
        impl_->application_sink->on_application_input_end(offset + i + part.size());
      impl_->provider->push(part.data(), part.size());
      if (impl_->application_sink)
        impl_->application_sink->on_application_input_consumed(offset + i + part.size());
    }
    impl_->cursor = offset + bytes.size();
  });
}

KirinoStatus Parser::next(std::shared_ptr<const Sample> &out) {
  out.reset();
  const auto status = impl_->operation([] {});
  if (status != KIRINO_OK)
    return status;
  std::erase_if(impl_->pending,
                [&](const auto &sample) { return !impl_->selected_sample(*sample); });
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
  const auto clock_status = impl_->clock.reset();
  if (clock_status != KIRINO_OK)
    return impl_->fail(clock_status);
  {
    const auto current = impl_->metadata.snapshot();
    if (current && current->inventory) {
      impl_->observation_pins.inventory = current->inventory;
      const auto count = current->inventory->services.size();
      impl_->observation_pins.remaining = count == 64 ? UINT64_MAX : (UINT64_C(1) << count) - 1;
    }
  }
  impl_->publish_application_route(std::nullopt);
  impl_->provider.reset();
  impl_->pending.clear();
  impl_->rows.clear();
  impl_->bank.clear();
  impl_->metadata.reset(observation);
  impl_->cancelled.store(false, std::memory_order_relaxed);
  impl_->terminal = KIRINO_OK;
  impl_->finished = false;
  impl_->cursor.reset();
  impl_->observation = observation;
  impl_->decode_order = 0;
  impl_->acquisition_shift_us.reset();
  impl_->resolve_selection();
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

KirinoServiceSelectionInfo Parser::selection_info() const { return impl_->selected; }

KirinoAcquisitionItem Parser::program_state(const ProgramSubject &subject) const {
  return impl_->metadata.program_state(subject);
}

KirinoAcquisitionItem Parser::service_state(const TableSource &source) const {
  return impl_->metadata.service_state(source);
}

const catalog::Identities *Parser::identity_registry() const noexcept {
  return impl_->identities.get();
}

bool Parser::has_timeline_origin() const noexcept { return impl_->timeline_origin_us.has_value(); }

std::optional<int64_t> Parser::timeline_origin() const noexcept {
  return impl_->timeline_origin_us;
}

std::optional<uint64_t> Parser::first_packet_offset() const noexcept {
  return impl_->provider ? impl_->provider->firstPacketOffset() : std::nullopt;
}

void Parser::continue_timeline(int64_t origin_us) noexcept {
  if (!impl_->timeline_origin_us)
    impl_->timeline_origin_us = origin_us;
}

uint64_t Parser::native_epoch() const noexcept { return impl_->clock.epoch(); }

uint64_t Parser::timeline_breaks() const noexcept { return impl_->clock.breaks(); }

Diagnostics Parser::diagnostics() const { return impl_->diagnostics; }
} // namespace kirino::mmt
