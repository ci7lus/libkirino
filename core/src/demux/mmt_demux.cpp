// SPDX-License-Identifier: MPL-2.0
#include "mmt_demux.hpp"
#include "demux_internal.hpp"
#include "si/si_internal.hpp"

namespace kirino::demux {
struct MMTDemux::Impl {
  mmt::Budget budget;
  std::shared_ptr<const mmt::Reservation> owner;
  InputReader reader;
  KirinoSourceIdentity *identity;
  KirinoDemuxConfig config;
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer{
      nullptr, kirino_analysis_destroy};
  bool observer_started = false;
  std::unique_ptr<mmt::Parser> parser;
  std::array<uint8_t, 1024> buffer{};
  KirinoStatus terminal = KIRINO_OK;
  bool eof = false;

  Impl(KirinoInput &input, KirinoDemuxConfig requested, mmt::Budget shared,
       std::shared_ptr<const mmt::Reservation> reservation)
      : budget(std::move(shared)), owner(std::move(reservation)),
        reader(kirino_input_source(&input)), identity(input.identity), config(requested) {
    if (!config.max_prepare_bytes)
      config.max_prepare_bytes = 8 * 1024 * 1024;
    if (!config.max_recovery_bytes)
      config.max_recovery_bytes = 8 * 1024 * 1024;
    if (!config.max_prepare_milliseconds)
      config.max_prepare_milliseconds = 5000;
    if (!config.max_recovery_milliseconds)
      config.max_recovery_milliseconds = 5000;
  }

  template <class F> KirinoStatus operation(bool prepare, F &&function) {
    if (terminal != KIRINO_OK)
      return terminal;
    reader.begin(prepare ? config.max_prepare_bytes : config.max_recovery_bytes, UINT64_MAX,
                 prepare ? config.max_prepare_milliseconds : config.max_recovery_milliseconds);

    struct End {
      InputReader &reader;

      ~End() { reader.end(); }
    } end{reader};

    auto status = api::boundary([&] {
      if (reader.interrupted())
        return reader.status();
      return function();
    });
    if (status != KIRINO_OK && status != KIRINO_END && status != KIRINO_AGAIN)
      terminal = status;
    return status;
  }

  KirinoStatus read() {
    if (eof)
      return KIRINO_END;
    const auto result = reader.read(buffer.data(), buffer.size());
    if (result.status == KIRINO_END) {
      eof = true;
      (void)kirino_analysis_finish(observer.get());
      return parser->finish();
    }
    if (result.status != KIRINO_OK)
      return result.status;
    if (!observer_started) {
      KirinoAnalysisProgress progress{};
      KirinoAcquisitionSummary summary{};
      (void)kirino_analysis_progress(observer.get(), &progress);
      (void)kirino_analysis_query(observer.get(), &summary);
      if (summary.finished || progress.next_offset != result.physical_offset)
        (void)kirino_analysis_begin_epoch(observer.get(), result.physical_offset, nullptr);
      observer_started = true;
    }
    (void)kirino_analysis_feed(observer.get(), buffer.data(), result.count, result.physical_offset);
    return parser->feed(std::span(buffer).first(result.count), result.physical_offset);
  }
};

MMTDemux::MMTDemux(KirinoInput &input, const KirinoDemuxConfig &config, mmt::Budget budget) {
  auto owner = budget.reserve(mmt::StorageKind::parser, sizeof(Impl) + 256);
  impl_ = std::make_unique<Impl>(input, config, std::move(budget), std::move(owner));
}

MMTDemux::~MMTDemux() = default;

KirinoStatus MMTDemux::initialize() {
  return impl_->operation(true, [&] {
    if (impl_->parser)
      return KIRINO_INVALID_DATA;
    const auto &config = impl_->config;
    if (config.dvr_clock || config.recording_origin ||
        config.inspection != KIRINO_INSPECTION_PLAYBACK)
      return KIRINO_UNSUPPORTED;
    if (config.observer) {
      if (kirino_analysis_identity(config.observer) != impl_->identity)
        return KIRINO_SOURCE_CHANGED;
      if (!config.observer->mmt())
        return KIRINO_UNSUPPORTED;
      if (!config.observer->mmt()->continuous())
        return KIRINO_INVALID_DATA;
      kirino_analysis_retain(config.observer);
      impl_->observer.reset(config.observer);
    } else {
      KirinoAnalysisConfig requested{};
      requested.identity = impl_->identity;
      requested.transport = KIRINO_TRANSPORT_MMT;
      requested.mode = KIRINO_ANALYSIS_CONTINUOUS;
      KirinoAnalysis *created = nullptr;
      const auto status = kirino_analysis_create(&requested, &created);
      if (status != KIRINO_OK)
        return status;
      impl_->observer.reset(created);
    }
    KirinoObservationID observation{};
    const auto acquired = next_acquisition(*impl_->identity, observation);
    if (acquired != KIRINO_OK)
      return acquired;
    mmt::StorageAdmission admission;
    if (config.buffer_admission)
      admission = [this](const mmt::CompressedStorage &projected) {
        if (projected.objects > (UINT64_MAX - projected.bytes) / mmt_packet_storage_bytes)
          return KIRINO_LIMIT;
        const auto bytes = projected.bytes + projected.objects * uint64_t(mmt_packet_storage_bytes);
        return impl_->config.buffer_admission(impl_->config.buffer_admission_context,
                                              projected.kind, bytes);
      };
    impl_->parser = std::make_unique<mmt::Parser>(
        observation, impl_->identity->catalog, observation.acquisition_epoch, impl_->budget,
        mmt::Collection::playback, selection::parse(config.selection), std::move(admission));
    for (;;) {
      const auto selected = impl_->parser->selection_info();
      if (selected.acquisition.state == KIRINO_ACQUISITION_STALE)
        return KIRINO_UNSUPPORTED;
      const auto information = impl_->parser->information();
      if (selected.acquisition.state == KIRINO_ACQUISITION_AVAILABLE && information &&
          information->inventory &&
          std::any_of(information->inventory->tracks.begin(), information->inventory->tracks.end(),
                      [&](const auto &track) {
                        const auto &description = track->data.description;
                        return description.service.value == selected.selected_service.value &&
                               (description.kind == KIRINO_MEDIA_AUDIO ||
                                description.kind == KIRINO_MEDIA_VIDEO);
                      }))
        return KIRINO_OK;
      const auto status = impl_->read();
      if (status != KIRINO_OK)
        return status;
    }
  });
}

KirinoStatus MMTDemux::next(KirinoPacket **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!impl_->parser)
    return KIRINO_INVALID_DATA;
  return impl_->operation(false, [&] {
    std::shared_ptr<const mmt::Sample> sample;
    for (;;) {
      if (impl_->parser->selection_info().acquisition.state == KIRINO_ACQUISITION_STALE)
        return KIRINO_UNSUPPORTED;
      const auto status = impl_->parser->next(sample);
      if (status != KIRINO_OK && status != KIRINO_AGAIN)
        return status;
      if (status == KIRINO_OK)
        break;
      const auto read = impl_->read();
      if (read != KIRINO_OK && read != KIRINO_END)
        return read;
    }
    auto reservation = impl_->budget.reserve(mmt::StorageKind::sample, mmt_packet_storage_bytes);
    auto packet = std::make_unique<KirinoPacket>();
    packet->mmt_reservation = std::move(reservation);
    packet->mmt_sample = std::move(sample);
    const auto &s = *packet->mmt_sample;
    const auto &d = s.configuration->data.description;
    auto &view = packet->view;
    view.service = d.service;
    view.track = s.header.track;
    view.observation = s.header.observation;
    view.configuration_revision = s.header.configuration_revision;
    view.codec = d.codec;
    view.pts = s.header.pts;
    view.dts = s.header.dts;
    view.duration = s.header.duration;
    view.epoch = s.header.epoch;
    view.corrupt = s.header.corrupt;
    view.payload = s.payload.data();
    view.payload_size = s.payload.size();
    view.physical_offset = -1;
    view.random_access = s.header.random_access;
    view.decode_order = s.header.decode_order;
    view.discontinuity = s.header.discontinuity;
    *out = packet.release();
    return KIRINO_OK;
  });
}

void MMTDemux::cancel() noexcept {
  if (impl_->parser)
    impl_->parser->cancel();
  impl_->reader.cancel();
}

void MMTDemux::suspend_deadline(bool suspended) { impl_->reader.suspend_deadline(suspended); }

std::unique_ptr<KirinoCatalog> MMTDemux::catalog() const {
  auto information = impl_->parser ? impl_->parser->information() : nullptr;
  if (!information || !information->inventory)
    throw api::Error{KIRINO_AGAIN};
  auto reservation = impl_->budget.reserve(
      mmt::StorageKind::catalog,
      sizeof(KirinoCatalog) + 256 +
          information->inventory->services.size() * sizeof(KirinoServiceView) +
          information->inventory->tracks.size() * sizeof(KirinoTrackView));
  auto result = std::make_unique<KirinoCatalog>();
  result->mmt_reservation = std::move(reservation);
  result->mmt_information = information;
  result->services.reserve(information->inventory->services.size());
  result->tracks.reserve(information->inventory->tracks.size());
  const auto selected = impl_->parser->selection_info().selected_service;
  for (const auto &service : information->inventory->services) {
    KirinoServiceView view{};
    view.id = service.id;
    view.selected = service.id.value == selected.value;
    view.transport.kind = KIRINO_TRANSPORT_MMT;
    view.transport.value.mmt = {
        mmt::context_view(service.transport.context),
        {service.transport.package.data(), service.transport.package.size()}};
    result->services.push_back(view);
  }
  for (const auto &track : information->inventory->tracks)
    result->tracks.push_back(track->track_view());
  result->view = {result->services.data(),
                  result->services.size(),
                  result->tracks.data(),
                  result->tracks.size(),
                  selected,
                  information->observation,
                  information->observation.acquisition_epoch};
  return result;
}

bool MMTDemux::catalog_changed(const KirinoCatalog &snapshot) const noexcept {
  auto information = impl_->parser ? impl_->parser->information() : nullptr;
  return !information || !information->inventory || !snapshot.mmt_information ||
         snapshot.mmt_information->inventory != information->inventory;
}

KirinoServiceSelectionInfo MMTDemux::selection_info() const {
  if (impl_->parser)
    return impl_->parser->selection_info();
  KirinoServiceSelectionInfo info{
      {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE},
      {},
      {impl_->identity->id, 0}};
  if (impl_->config.selection.kind == KIRINO_SERVICE_TS)
    info.acquisition = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
  return info;
}

KirinoAnalysis *MMTDemux::analysis() const noexcept { return impl_->observer.get(); }
} // namespace kirino::demux
