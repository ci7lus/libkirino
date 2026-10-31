// SPDX-License-Identifier: MPL-2.0
#include "mmt_demux.hpp"
#include "analysis/transport_capabilities.hpp"
#include "demux_internal.hpp"
#include "mmt/index.hpp"
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include "timing/mmt_clock_journal.hpp"

namespace kirino::demux {
struct MMTDemux::Impl {
  mmt::Budget budget;
  std::shared_ptr<const mmt::Reservation> owner;
  InputReader reader;
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> primary{nullptr,
                                                                        kirino_input_release};
  mmt::Index index;
  KirinoSourceIdentity *identity;
  KirinoDemuxConfig config;
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer{
      nullptr, kirino_analysis_destroy};
  bool observer_started = false;
  std::unique_ptr<mmt::Parser> parser;
  std::array<uint8_t, 1024> buffer{};
  KirinoStatus terminal = KIRINO_OK;
  bool eof = false, input_head = false;
  std::shared_ptr<const KirinoClockEvidence> last_clock;
  std::array<std::shared_ptr<const KirinoClockEvidence>, 256> head_components{};
  size_t head_count = 0;
  uint64_t head_epoch = 0;
  KirinoRecordingOriginView established_origin{};
  std::shared_ptr<const timing::MMTClockRoot> origin_keys;

  KirinoRecordingOriginView media_origin(const timing::MMTClockHistory &history) {
    KirinoRecordingOriginView out{};
    out.source = identity->id;
    out.state = KIRINO_RECORDING_ORIGIN_PENDING;
    out.reason = KIRINO_RECORDING_REASON_HEAD_MISSING;
    const auto pending = [&](KirinoRecordingOriginReason reason) {
      if (!established_origin.estimated_utc.valid)
        return out;
      auto value = established_origin;
      value.lower_utc = value.upper_utc = {};
      value.precision = KIRINO_RECORDING_PRECISION_DEGRADED;
      value.reason = reason;
      return value;
    };
    if (!last_clock)
      return pending(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
    out.service = last_clock->point.service;
    out.transport.kind = KIRINO_TRANSPORT_MMT;
    out.transport.value.mmt = {last_clock->point.value.mmt.track.value.mmt.context,
                               last_clock->point.value.mmt.track.value.mmt.package_id};
    out.origin_identity = last_clock->point.media_observation.acquisition_epoch;
    out.continuity_identity = head_epoch;
    if (!input_head || !parser || !head_count || parser->diagnostics().malformed ||
        parser->diagnostics().discontinuities)
      return pending(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
    const auto root = parser->information();
    if (!root || !root->inventory)
      return pending(KIRINO_RECORDING_REASON_MAPPING_PENDING);
    size_t selected = 0;
    for (const auto &track : root->inventory->tracks) {
      const auto &d = track->data.description;
      if (d.service.value != out.service.value ||
          (d.kind != KIRINO_MEDIA_AUDIO && d.kind != KIRINO_MEDIA_VIDEO))
        continue;
      ++selected;
      if (std::none_of(
              head_components.begin(), head_components.begin() + head_count, [&](const auto &p) {
                return p->point.track.value == d.track.value && p->native_epoch == head_epoch &&
                       p->point.media_configuration_revision == d.revision;
              }))
        return pending(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
    }
    if (!selected || selected != head_count)
      return pending(KIRINO_RECORDING_REASON_HEAD_MISSING);
    out.head_coverage = true;
    out.media_origin = timing::micros(INT64_MAX);
    const KirinoClockEvidence *first = nullptr;
    for (size_t i = 0; i < head_count; ++i)
      if (head_components[i]->begin_us < out.media_origin.value) {
        first = head_components[i].get();
        out.media_origin = timing::micros(first->begin_us);
      }
    out.reason = KIRINO_RECORDING_REASON_NO_UTC_ANCHOR;
    const auto projected = timing::project_mmt_clock(*first, history, first->begin_us);
    if (projected.state != KIRINO_PROJECTION_KNOWN)
      return pending(projected.state == KIRINO_PROJECTION_AMBIGUOUS
                         ? KIRINO_RECORDING_REASON_CONFLICT
                         : KIRINO_RECORDING_REASON_MAPPING_PENDING);
    out.lower_utc = projected.utc_lower;
    out.upper_utc = projected.utc_upper;
    out.estimated_utc = timing::micros(projected.utc_lower.value +
                                       (projected.utc_upper.value - projected.utc_lower.value) / 2);
    out.anchor_resolution = timing::micros(1);
    out.has_anchor = true;
    for (const auto &n : history.ntp)
      if (n.qualified)
        out.first_anchor_offset = n.offset;
    out.state = KIRINO_RECORDING_ORIGIN_ESTIMATED;
    out.precision = KIRINO_RECORDING_PRECISION_BOUNDED;
    out.reason = KIRINO_RECORDING_REASON_NONE;
    established_origin = out;
    origin_keys = std::get<std::shared_ptr<const timing::MMTClockRoot>>(first->source);
    return out;
  }

  void observe_media(const mmt::Sample &sample,
                     const std::shared_ptr<const KirinoClockEvidence> &clock) {
    if (head_epoch && head_epoch != sample.header.epoch) {
      head_components.fill({});
      head_count = 0;
      last_clock.reset();
    }
    if (!clock)
      return;
    last_clock = clock;
    if (!head_epoch)
      head_epoch = clock->native_epoch;
    const auto &s = clock->point.value.mmt;
    const auto &mapping = *std::get<std::shared_ptr<const timing::MMTClockRoot>>(clock->source);
    if (mapping.route_generation != 1)
      return;
    const auto &declared = clock->extended_mapping->extended;
    int64_t earliest = INT64_MAX;
    for (size_t i = 0; i < declared.dts_pts_offsets.size(); ++i)
      earliest = std::min(earliest, -int64_t(declared.decoding_time_offset) +
                                        int64_t(i) * declared.pts_offsets[0] +
                                        declared.dts_pts_offsets[i]);
    if (s.pts.ticks != earliest)
      return;
    if (head_epoch != clock->native_epoch || !s.ordinal_qualified || !s.initial_media_head ||
        s.access_unit_index || s.input_range.begin != s.mpu_head.begin ||
        head_count == head_components.size())
      return;
    if (std::none_of(
            head_components.begin(), head_components.begin() + head_count,
            [&](const auto &p) { return p->point.track.value == clock->point.track.value; }))
      head_components[head_count++] = clock;
  }

  Impl(KirinoInput &input, KirinoDemuxConfig requested, mmt::Budget shared,
       std::shared_ptr<const mmt::Reservation> reservation)
      : budget(std::move(shared)), owner(std::move(reservation)),
        reader(kirino_input_source(&input)), index(budget), identity(input.identity),
        config(requested) {
    kirino_input_retain(&input);
    primary.reset(&input);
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
      input_head = result.physical_offset == 0;
      index.source_head(input_head);
      KirinoAnalysisProgress progress{};
      KirinoAcquisitionSummary summary{};
      (void)kirino_analysis_progress(observer.get(), &progress);
      (void)kirino_analysis_query(observer.get(), &summary);
      if (summary.finished || progress.next_offset != result.physical_offset)
        (void)kirino_analysis_begin_epoch(observer.get(), result.physical_offset, nullptr);
      observer_started = true;
    }
    (void)kirino_analysis_feed(observer.get(), buffer.data(), result.count, result.physical_offset);
    const auto status = parser->feed(std::span(buffer).first(result.count), result.physical_offset);
    index.observe_raw(std::span(buffer).first(result.count), result.physical_offset, *parser);
    return status;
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
      requested.observe_clock = true;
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
    packet->clock = impl_->observer->mmt()->bind_sample_clock(impl_->identity, s, *impl_->parser,
                                                              impl_->budget);
    impl_->observe_media(s, packet->clock);
    impl_->index.observe(s, *impl_->parser);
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

KirinoStatus MMTDemux::clock_snapshot(KirinoClockSnapshot **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return api::boundary([&] {
    KirinoClockSnapshot *raw = nullptr;
    const auto status = kirino_analysis_clock_snapshot(impl_->observer.get(), &raw);
    if (status != KIRINO_OK)
      return status;
    std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)> source(
        raw, kirino_clock_snapshot_release);
    const auto bytes =
        sizeof(KirinoClockSnapshot) + timing::clock_allocation_overhead +
        raw->intervals.size() * sizeof(KirinoClockIntervalView) +
        raw->anchors.size() * sizeof(KirinoClockAnchorView) +
        (raw->points.size() + 1) * (sizeof(KirinoClockPointView) + sizeof(raw->evidence[0]));
    auto allocation = timing::reserve_clock(impl_->budget, {0, bytes, bytes, 0});
    auto value = std::make_unique<KirinoClockSnapshot>();
    value->reservation = std::move(allocation);
    value->budget = impl_->budget;
    value->view = raw->view;
    value->mmt_history = raw->mmt_history;
    value->media_scope_evidence = impl_->last_clock;
    value->intervals = raw->intervals;
    value->anchors = raw->anchors;
    value->points.reserve(raw->points.size() + 1);
    value->evidence.reserve(raw->evidence.size() + 1);
    value->points.assign(raw->points.begin(), raw->points.end());
    value->evidence.assign(raw->evidence.begin(), raw->evidence.end());
    if (impl_->last_clock) {
      value->evidence.push_back(impl_->last_clock);
      value->points.push_back(impl_->last_clock->point);
    }
    if (value->mmt_history)
      value->view.recording_origin = impl_->media_origin(*value->mmt_history);
    value->recording_origin_keys = impl_->origin_keys;
    value->media_native_epoch = impl_->parser->native_epoch();
    value->view.origin_observed = value->view.recording_origin.head_coverage;
    value->view.points = value->points.data();
    value->view.point_count = value->points.size();
    value->view.intervals = value->intervals.data();
    value->view.anchors = value->anchors.data();
    *out = value.release();
    return KIRINO_OK;
  });
}

KirinoStatus MMTDemux::clock_publication(KirinoClockPublication **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return api::boundary([&] {
    KirinoClockPublication *raw = nullptr;
    const auto status = kirino_analysis_clock_publication(impl_->observer.get(), &raw);
    if (status != KIRINO_OK)
      return status;
    std::unique_ptr<KirinoClockPublication, decltype(&kirino_clock_publication_release)> source(
        raw, kirino_clock_publication_release);
    auto allocation = timing::reserve_clock(
        impl_->budget,
        {0, 0, sizeof(KirinoClockPublication) + timing::clock_allocation_overhead, 0});
    auto value = std::make_unique<KirinoClockPublication>();
    value->reservation = std::move(allocation);
    value->budget = impl_->budget;
    value->observation = raw->observation;
    value->revision = raw->revision;
    value->first_serial = raw->first_serial;
    value->last_serial = raw->last_serial;
    value->journal = raw->journal;
    value->mmt_history = raw->mmt_history;
    value->media_scope_evidence = impl_->last_clock;
    value->recording_origin =
        value->mmt_history ? impl_->media_origin(*value->mmt_history) : raw->recording_origin;
    value->recording_origin_keys = impl_->origin_keys;
    value->media_native_epoch = impl_->parser->native_epoch();
    value->source_origin_proven =
        value->recording_origin.precision == KIRINO_RECORDING_PRECISION_BOUNDED;
    *out = value.release();
    return KIRINO_OK;
  });
}

KirinoAnalysis *MMTDemux::analysis() const noexcept { return impl_->observer.get(); }

KirinoStatus MMTDemux::prepare_resume(KirinoInput &input, const KirinoResumeRequest &request,
                                      KirinoResumeProof **out, KirinoResumeReport &report) {
  *out = nullptr;
  report = {};
  if (&input == impl_->primary.get() || input.reader.aliases(impl_->primary->reader)) {
    report.reason = KIRINO_RESUME_ALIAS;
    return KIRINO_INVALID_DATA;
  }
  if (input.identity != impl_->identity) {
    report.reason = KIRINO_RESUME_SOURCE;
    return KIRINO_SOURCE_CHANGED;
  }
  if (request.track.value && request.track.source.value != impl_->identity->id.value) {
    report.reason = KIRINO_RESUME_SCOPE;
    return KIRINO_SOURCE_CHANGED;
  }
  if (request.target.valid && request.target.timescale <= 0) {
    report.reason = KIRINO_RESUME_SCOPE;
    return KIRINO_INVALID_DATA;
  }
  const auto result = api::boundary([&] {
    const auto wrapper_bytes = sizeof(KirinoResumeProof) + 256;
    auto bounded = request;
    const auto metadata_limit = request.max_metadata_bytes
                                    ? std::min<size_t>(request.max_metadata_bytes, 2 * 1024 * 1024)
                                    : 2 * 1024 * 1024;
    if (metadata_limit <= wrapper_bytes) {
      report.reason = KIRINO_RESUME_LIMIT;
      return KIRINO_LIMIT;
    }
    bounded.max_metadata_bytes = metadata_limit - wrapper_bytes;
    auto reservation = impl_->budget.reserve(mmt::StorageKind::index, wrapper_bytes);
    auto handle = std::make_unique<KirinoResumeProof>();
    handle->reservation = std::move(reservation);
    const auto status = impl_->index.resolve(bounded, input, *impl_->identity, *impl_->parser,
                                             handle->value, report);
    if (status == KIRINO_OK)
      *out = handle.release();
    return status;
  });
  if (result != KIRINO_OK && report.reason == KIRINO_RESUME_ACQUIRED)
    report.reason = result == KIRINO_LIMIT || result == KIRINO_NO_MEMORY ? KIRINO_RESUME_LIMIT
                                                                         : KIRINO_RESUME_IO;
  return result;
}

KirinoTransportCapabilities MMTDemux::transport_capabilities() const {
  auto value = analysis::transport_capabilities(KIRINO_TRANSPORT_MMT);
  if (impl_->parser && impl_->index.current(*impl_->parser))
    value.save = {KIRINO_CAPABILITY_AVAILABLE, 0};
  return value;
}
} // namespace kirino::demux
