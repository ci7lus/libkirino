// SPDX-License-Identifier: MPL-2.0
#include "mmt_demux.hpp"
#include "analysis/transport_capabilities.hpp"
#include "api/frame_internal.hpp"
#include "demux_internal.hpp"
#include "mmt/hevc_format.hpp"
#include "mmt/index.hpp"
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include "timing/mmt_clock_journal.hpp"
#include <deque>
#include <map>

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

  struct HeadComponent {
    KirinoTrackID track{};
    uint64_t revision = 0;
    std::optional<mmt::SampleClockInput> input;
    mmt::HeadCoordinate coordinate;
    std::shared_ptr<const KirinoClockEvidence> clock;
  };

  std::array<HeadComponent, 256> head_components{};
  size_t head_count = 0;
  uint64_t head_epoch = 0, head_breaks = 0, head_malformed = 0, head_discontinuities = 0;
  bool head_started = false, head_lost = false;
  std::optional<uint64_t> head_binding_revision;

  // One open run per track; closed runs stay visible to run_at while packets
  // still own them, independently of their queued end events. Packets own the
  // Run itself, so the inventory below is only an index of the most recent
  // closed runs: past its bound the oldest record is forgotten, not the run.
  struct Closed {
    uint64_t id;
    std::weak_ptr<Run> owner;
  };

  std::vector<std::shared_ptr<Run>> open_runs;
  std::vector<Closed> closed_runs;
  std::deque<KirinoDemuxRunEnd> run_ends;
  std::shared_ptr<Run> inventory_owner;
  std::shared_ptr<const mmt::Inventory> checked_inventory;
  uint64_t next_run_id = 1;
  uint64_t delivered_epoch = 0;          // Native timing epoch of the last packet returned.
  std::unique_ptr<KirinoPacket> pending; // First packet after a byte seek.

  void invalidate_runs(KirinoDemuxRunEndReason reason) {
    while (!open_runs.empty())
      close_run(open_runs.begin(), reason);
  }

  std::shared_ptr<KirinoMediaCatalog> media_cache;
  std::shared_ptr<const mmt::Inventory> media_inventory;
  uint64_t media_revision = 0;

  struct InspectedVideo {
    uint64_t revision;
    mmt::HEVCFormat value;
    std::shared_ptr<const mmt::Reservation> allocation;
  };

  std::map<uint64_t, InspectedVideo> video_formats;
  bool runs_finished = false;
  timing::TrackBitrates *bitrates = nullptr;

  void close_run(std::vector<std::shared_ptr<Run>>::iterator run, KirinoDemuxRunEndReason reason) {
    // Unowned closed runs leave the inventory even before their end is polled,
    // so a consumer that never polls stays bounded by the runs it still holds.
    std::erase_if(closed_runs, [](const auto &c) { return c.owner.expired(); });
    if (closed_runs.size() >= 256)
      closed_runs.erase(closed_runs.begin());
    if (run_ends.size() >= 4096)
      run_ends.pop_front();
    auto &r = **run;
    r.retired = r.sealing = r.closed = true;
    r.end_reason = reason;
    if (bitrates && reason != KIRINO_RUN_END_SOURCE_END)
      bitrates->retire(r.view);
    run_ends.push_back({r.view.run_id, r.view.track.id, r.view.epoch, reason, -1});
    closed_runs.push_back({r.view.run_id, *run});
    open_runs.erase(run);
  }

  std::shared_ptr<const Run> bind_run(const mmt::Sample &sample, int64_t offset) {
    const auto &h = sample.header;
    auto run = std::find_if(open_runs.begin(), open_runs.end(),
                            [&](const auto &r) { return r->view.track.id.value == h.track.value; });
    if (run != open_runs.end()) {
      if ((*run)->view.track.configuration_revision == h.configuration_revision &&
          (*run)->view.epoch == h.epoch)
        return *run;
      close_run(run, KIRINO_RUN_END_SUCCESSOR);
    }
    auto created = std::make_shared<Run>();
    created->mmt_configuration = sample.configuration;
    created->view = {next_run_id++, sample.configuration->track_view(), h.epoch,
                     uint64_t(std::max<int64_t>(offset, 0))};
    open_runs.push_back(created);
    return created;
  }

  // The parser drops a removed track's pending samples with its row, so no
  // media of that run can still arrive.
  void retire_removed_tracks() {
    const auto information = parser ? parser->information() : nullptr;
    if (!information || !information->inventory || information->inventory == checked_inventory)
      return;
    checked_inventory = information->inventory;
    std::erase_if(video_formats, [&](const auto &entry) {
      return std::none_of(checked_inventory->tracks.begin(), checked_inventory->tracks.end(),
                          [&](const auto &track) {
                            const auto &d = track->data.description;
                            return d.track.value == entry.first &&
                                   d.revision == entry.second.revision;
                          });
    });
    for (auto run = open_runs.begin(); run != open_runs.end();) {
      const auto id = (*run)->view.track.id.value;
      const bool present =
          std::any_of(checked_inventory->tracks.begin(), checked_inventory->tracks.end(),
                      [&](const auto &track) { return track->data.description.track.value == id; });
      if (present)
        ++run;
      else
        close_run(run, KIRINO_RUN_END_TRACK_REMOVED);
    }
  }

  void finish_runs() {
    if (runs_finished)
      return;
    while (!open_runs.empty())
      close_run(open_runs.begin(), KIRINO_RUN_END_SOURCE_END);
    runs_finished = true;
  }

  void lose_head(KirinoRecordingOriginReason reason) {
    if (head_lost)
      return;
    head_lost = true;
    head_components = {};
    head_count = 0;
    observer->mmt()->invalidate_recording_head(reason);
  }

  void check_head_continuity() {
    if (!head_started || head_lost)
      return;
    const auto d = parser->diagnostics();
    if (parser->native_epoch() != head_epoch || parser->timeline_breaks() != head_breaks ||
        d.malformed > head_malformed || d.discontinuities > head_discontinuities) {
      lose_head(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
      return;
    }
    const auto root = parser->information();
    if (!root || !root->inventory)
      return;
    size_t count = 0;
    for (size_t i = 0; i < head_count; ++i) {
      const auto current = std::find_if(
          root->inventory->tracks.begin(), root->inventory->tracks.end(), [&](const auto &track) {
            return track->data.description.track.value == head_components[i].track.value &&
                   track->data.description.revision == head_components[i].revision;
          });
      if (current == root->inventory->tracks.end()) {
        lose_head(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
        return;
      }
      const auto service = (*current)->data.description.service;
      if (!i)
        for (const auto &track : root->inventory->tracks)
          if (track->data.description.service.value == service.value &&
              (track->data.description.kind == KIRINO_MEDIA_AUDIO ||
               track->data.description.kind == KIRINO_MEDIA_VIDEO))
            ++count;
    }
    if (count != head_count)
      lose_head(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  }

  void report_head() {
    if (!input_head || !head_started || head_lost || !head_count)
      return;
    check_head_continuity();
    if (head_lost)
      return;
    auto &analysis = *observer->mmt();
    for (size_t i = 0; i < head_count; ++i)
      if (!head_components[i].input)
        return;
    if (head_binding_revision == analysis.clock_revision())
      return;
    head_binding_revision = analysis.clock_revision();
    for (size_t i = 0; i < head_count; ++i) {
      auto &head = head_components[i];
      head.clock = analysis.bind_sample_clock(identity, *head.input, *parser, budget);
      if (!head.clock)
        return;
    }
    size_t first = 0;
    const auto earlier = [&](size_t i, size_t j) {
      const auto &a = head_components[i], &b = head_components[j];
      const auto order = mmt::compare_heads(a.coordinate, b.coordinate);
      if (order)
        return order < 0;
      return std::tie(a.clock->point.physical_offset, a.track.value) <
             std::tie(b.clock->point.physical_offset, b.track.value);
    };
    for (size_t i = 1; i < head_count; ++i)
      if (earlier(i, first))
        first = i;
    for (size_t i = 0; i < head_count; ++i)
      if (i != first)
        analysis.observe_recording_head(head_components[i].clock,
                                        head_components[i].coordinate.media, head_count, true,
                                        false, head_components[i].coordinate.rounded);
    analysis.observe_recording_head(head_components[first].clock,
                                    head_components[first].coordinate.media, head_count, true, true,
                                    head_components[first].coordinate.rounded);
    const auto initial_boundary = parser->first_packet_offset();
    if (auto origin = parser->timeline_origin(); origin && initial_boundary) {
      uint64_t end = 0;
      for (size_t i = 0; i < head_count; ++i)
        end = std::max(end, head_components[i].clock->point.value.mmt.input_range.end);
      analysis.certify_recording_head(*origin, *initial_boundary, end,
                                      head_components[first].clock);
    }
  }

  void observe_media(const mmt::Sample &sample,
                     const std::shared_ptr<const KirinoClockEvidence> &clock) {
    const auto &h = sample.header;
    const auto &description = sample.configuration->data.description;
    if (clock)
      last_clock = clock;
    if (description.kind != KIRINO_MEDIA_AUDIO && description.kind != KIRINO_MEDIA_VIDEO)
      return;
    if (!input_head || head_lost)
      return;
    if (!head_started) {
      head_started = true;
      head_epoch = h.epoch;
      head_breaks = h.timeline_breaks;
      head_malformed = h.malformed_count;
      head_discontinuities = h.discontinuity_count;
      const auto root = parser->information();
      if (!root || !root->inventory) {
        lose_head(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
        return;
      }
      for (const auto &track : root->inventory->tracks) {
        const auto &d = track->data.description;
        if (d.service.value != description.service.value ||
            (d.kind != KIRINO_MEDIA_AUDIO && d.kind != KIRINO_MEDIA_VIDEO))
          continue;
        if (head_count == head_components.size()) {
          lose_head(KIRINO_RECORDING_REASON_LIMIT);
          return;
        }
        auto &head = head_components[head_count++];
        head.track = d.track;
        head.revision = d.revision;
      }
    }
    check_head_continuity();
    if (head_lost)
      return;
    auto head = std::find_if(head_components.begin(), head_components.begin() + head_count,
                             [&](const auto &v) { return v.track.value == h.track.value; });
    if (head != head_components.begin() + head_count &&
        head->revision != h.configuration_revision) {
      lose_head(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
      return;
    }
    if (head == head_components.begin() + head_count || head->input || !h.source_timing ||
        !h.mpu_sequence_number || !h.input_range || !h.pts.valid)
      return;
    const auto &t = *h.source_timing;
    if (t.declaration_limited) {
      lose_head(KIRINO_RECORDING_REASON_LIMIT);
      return;
    }
    if (!t.declaration || t.declaration->route_generation != 1 || !t.ordinal_qualified ||
        !t.mpu_head || t.access_unit_index || h.input_range->begin != t.mpu_head->begin ||
        t.index_from_sample_number)
      return;
    const auto &declared = t.declaration->value;
    const auto &e = declared.extended;
    if (e.sequence != *h.mpu_sequence_number ||
        declared.timestamp.sequence != *h.mpu_sequence_number)
      return;
    const auto coordinate = mmt::declared_head(h);
    if (!coordinate) {
      lose_head(KIRINO_RECORDING_REASON_LIMIT);
      return;
    }
    mmt::SampleClockInput retained;
    if (mmt::SampleClockInput::retain(sample, budget, retained) != KIRINO_OK) {
      lose_head(KIRINO_RECORDING_REASON_LIMIT);
      return;
    }
    head->input = std::move(retained);
    head->coordinate = *coordinate;
    head->clock = clock;
    head_binding_revision.reset();
    report_head();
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

  template <class F> KirinoStatus operation(bool prepare, F &&function, uint32_t milliseconds = 0) {
    if (terminal != KIRINO_OK)
      return terminal;
    const auto fallback =
        prepare ? config.max_prepare_milliseconds : config.max_recovery_milliseconds;
    reader.begin(prepare ? config.max_prepare_bytes : config.max_recovery_bytes, UINT64_MAX,
                 milliseconds ? milliseconds : fallback);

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
    const auto status = parser->feed(std::span(buffer).first(result.count), result.physical_offset);
    check_head_continuity();
    (void)kirino_analysis_feed(observer.get(), buffer.data(), result.count, result.physical_offset);
    report_head();
    index.observe_raw(std::span(buffer).first(result.count), result.physical_offset, *parser);
    return status;
  }
};

MMTDemux::MMTDemux(KirinoInput &input, const KirinoDemuxConfig &config, mmt::Budget budget,
                   timing::TrackBitrates *bitrates) {
  auto owner = budget.reserve(mmt::StorageKind::parser, sizeof(Impl) + 256);
  impl_ = std::make_unique<Impl>(input, config, std::move(budget), std::move(owner));
  impl_->bitrates = bitrates;
}

MMTDemux::~MMTDemux() = default;

uint32_t MMTDemux::prepare_milliseconds() const noexcept {
  return impl_->config.max_prepare_milliseconds;
}

KirinoStatus MMTDemux::initialize() {
  return impl_->operation(true, [&] {
    if (impl_->parser)
      return KIRINO_INVALID_DATA;
    const auto &config = impl_->config;
    if (config.recording_origin)
      return KIRINO_UNSUPPORTED;
    // A positioned TLV history reader continues its history index timeline.
    std::optional<int64_t> dvr_origin;
    if (const auto *c = config.dvr_clock) {
      if (c->transport != KIRINO_DVR_TRANSPORT_TLV ||
          (c->coordinate_kind != KIRINO_DVR_NORMALIZED_TLV &&
           c->coordinate_kind != KIRINO_DVR_RAW_HTTP) ||
          !c->dvr_id || c->source.value != kirino_source_identity_id(impl_->identity).value ||
          !c->service.value || !c->timeline_epoch || c->bootstrap_begin >= c->bootstrap_end ||
          !c->tlv.target.valid || c->tlv.target.timescale <= 0)
        return KIRINO_UNSUPPORTED;
      if (c->tlv.has_timeline_origin)
        dvr_origin = c->tlv.timeline_origin_us;
    }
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
    if (dvr_origin)
      impl_->parser->continue_timeline(*dvr_origin);
    else if (config.has_mmt_timeline_origin)
      impl_->parser->continue_timeline(config.mmt_timeline_origin_us);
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
                      })) {
        impl_->observer->mmt()->confirm_recording_service(*impl_->parser);
        return KIRINO_OK;
      }
      const auto status = impl_->read();
      if (status != KIRINO_OK)
        return status;
    }
  });
}

KirinoStatus MMTDemux::next(KirinoPacket **out, uint32_t milliseconds) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!impl_->parser)
    return KIRINO_INVALID_DATA;
  return impl_->operation(
      false,
      [&] {
        // The packet held after a byte seek is delivered under the same cancel and
        // terminal checks as one read now.
        if (impl_->pending) {
          *out = impl_->pending.release();
          return KIRINO_OK;
        }
        std::shared_ptr<const mmt::Sample> sample;
        for (;;) {
          if (impl_->parser->selection_info().acquisition.state == KIRINO_ACQUISITION_STALE)
            return KIRINO_UNSUPPORTED;
          const auto status = impl_->parser->next(sample);
          if (status == KIRINO_END)
            impl_->finish_runs();
          if (status != KIRINO_OK && status != KIRINO_AGAIN)
            return status;
          if (status == KIRINO_OK)
            break;
          const auto read = impl_->read();
          if (read != KIRINO_OK && read != KIRINO_END)
            return read;
        }
        auto reservation =
            impl_->budget.reserve(mmt::StorageKind::sample, mmt_packet_storage_bytes);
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
        if (s.header.input_range) {
          view.has_input_range = true;
          view.input_begin = s.header.input_range->begin;
          view.input_end = s.header.input_range->end;
        }
        view.physical_offset = view.has_input_range ? int64_t(view.input_begin) : -1;
        view.random_access = s.header.random_access;
        view.decode_order = s.header.decode_order;
        view.discontinuity = s.header.discontinuity;
        auto &analysis = *impl_->observer->mmt();
        analysis.observe_recording_continuity(s, *impl_->parser);
        packet->clock = analysis.bind_sample_clock(impl_->identity, {s.header, s.configuration, {}},
                                                   *impl_->parser, impl_->budget);
        impl_->observe_media(s, packet->clock);
        if (packet->clock && (d.kind == KIRINO_MEDIA_AUDIO || d.kind == KIRINO_MEDIA_VIDEO))
          analysis.observe_recording_sample(*packet->clock);
        impl_->index.observe(s, *impl_->parser);
        impl_->retire_removed_tracks();
        if (impl_->config.inspection == KIRINO_INSPECTION_HEADERS_ONLY &&
            d.kind == KIRINO_MEDIA_VIDEO &&
            (!impl_->video_formats.contains(d.track.value) || s.header.random_access))
          if (const auto format = mmt::parse_hevc_format(s.payload, impl_->budget)) {
            auto found = impl_->video_formats.find(d.track.value);
            if (found == impl_->video_formats.end()) {
              auto allocation = impl_->budget.reserve(
                  mmt::StorageKind::catalog, sizeof(Impl::InspectedVideo) + 4 * sizeof(void *));
              impl_->video_formats.emplace(
                  d.track.value, Impl::InspectedVideo{d.revision, *format, std::move(allocation)});
            } else
              found->second.value = *format;
            impl_->media_cache.reset();
          }
        packet->run = impl_->bind_run(s, view.physical_offset);
        impl_->delivered_epoch = s.header.epoch;
        *out = packet.release();
        return KIRINO_OK;
      },
      milliseconds);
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
  // Consumers decode packets under the catalog epoch, which is the native timing
  // epoch packets carry, not the acquisition epoch.
  const auto epoch =
      impl_->delivered_epoch ? impl_->delivered_epoch : impl_->parser->native_epoch();
  result->view = {result->services.data(),
                  result->services.size(),
                  result->tracks.data(),
                  result->tracks.size(),
                  selected,
                  information->observation,
                  epoch};
  return result;
}

namespace {
// Decode support of the public decoder for an MMT track, before any frame.
KirinoCapability decode_capability(const mmt::TrackConfiguration::Description &d) {
  constexpr KirinoCapability pending{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_FORMAT};
  constexpr KirinoCapability unsupported{KIRINO_CAPABILITY_UNSUPPORTED,
                                         KIRINO_CAPABILITY_REASON_FORMAT};
  switch (d.codec) {
  case KIRINO_CODEC_HEVC:
  case KIRINO_CODEC_B62:
    return pending;
  case KIRINO_CODEC_AAC_LATM:
    return d.audio.channels <= kirino::max_audio_channels ? pending : unsupported;
  case KIRINO_CODEC_UNKNOWN:
    return {KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_UNKNOWN_CODEC};
  default:
    return unsupported;
  }
}
} // namespace

KirinoMediaCatalog *MMTDemux::media_catalog() {
  const auto information = impl_->parser ? impl_->parser->information() : nullptr;
  if (!information || !information->inventory)
    throw api::Error{KIRINO_AGAIN};
  if (impl_->media_cache && impl_->media_inventory == information->inventory) {
    kirino_media_catalog_retain(impl_->media_cache.get());
    return impl_->media_cache.get();
  }
  const auto &inventory = information->inventory;
  auto out = std::make_unique<KirinoMediaCatalog>();
  out->budget_reservation = impl_->budget.reserve(
      mmt::StorageKind::catalog, sizeof(KirinoMediaCatalog) + 256 +
                                     inventory->services.size() * sizeof(KirinoMediaServiceView) +
                                     inventory->tracks.size() * sizeof(KirinoMediaTrackView));
  out->backing = inventory;
  uint64_t offset = 0;
  for (const auto &m : information->mpt_evidence)
    offset = std::max(offset, m->input_range.end);
  const auto selected = impl_->parser->selection_info().selected_service;
  out->services.reserve(inventory->services.size());
  out->tracks.reserve(inventory->tracks.size());
  for (const auto &service : inventory->services) {
    KirinoMediaServiceView view{};
    view.id = service.id;
    view.selected = service.id.value == selected.value;
    view.transport.kind = KIRINO_TRANSPORT_MMT;
    view.transport.value.mmt = {
        mmt::context_view(service.transport.context),
        {service.transport.package.data(), service.transport.package.size()}};
    out->services.push_back(view);
  }
  for (const auto &track : inventory->tracks) {
    const auto &data = track->data;
    const auto &d = data.description;
    KirinoMediaTrackView t{};
    t.id = d.track;
    t.observed_offset = offset;
    t.service = d.service;
    t.kind = d.kind;
    t.codec = d.codec;
    t.has_component_tag = d.component_tag.has_value();
    t.component_tag = d.component_tag.value_or(0);
    t.caption_plane = d.caption_plane;
    t.caption_profile = d.caption_profile;
    t.caption_format = d.caption_format;
    t.has_caption_subtitle_tag = d.subtitle.has_value();
    t.caption_subtitle_tag = d.subtitle ? d.subtitle->tag : 0;
    t.languages = data.languages.data();
    t.language_count = data.languages.size();
    t.audio = d.audio;
    t.video = d.video;
    t.transport = track->track_view().transport;
    t.demux = {KIRINO_CAPABILITY_AVAILABLE, 0};
    t.decode = decode_capability(d);
    t.output = t.decode.state == KIRINO_CAPABILITY_UNSUPPORTED
                   ? t.decode
                   : KirinoCapability{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_OUTPUT};
    if (const auto format = impl_->video_formats.find(d.track.value);
        format != impl_->video_formats.end() && format->second.revision == d.revision) {
      t.video.width = format->second.value.width;
      t.video.height = format->second.value.height;
      t.video.dimensions_evidence = KIRINO_EVIDENCE_HEADER;
      t.video.nominal_frame_rate = format->second.value.nominal_frame_rate;
      t.codec_metadata = format->second.value.codec_metadata;
      t.decode = format->second.value.capability;
      if (t.decode.state == KIRINO_CAPABILITY_UNSUPPORTED)
        t.output = t.decode;
    }
    t.selection = t.output;
    out->tracks.push_back(t);
  }
  out->view = {impl_->identity->id,
               information->observation,
               ++impl_->media_revision,
               offset,
               selected,
               out->services.data(),
               out->services.size(),
               out->tracks.data(),
               out->tracks.size()};
  impl_->media_cache.reset(out.release(), kirino_media_catalog_release);
  impl_->media_inventory = inventory;
  kirino_media_catalog_retain(impl_->media_cache.get());
  return impl_->media_cache.get();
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
    value->recording_origin_owner = raw->recording_origin_owner;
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
    value->recording_origin = raw->recording_origin;
    value->recording_origin_owner = raw->recording_origin_owner;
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
  if (const auto information = impl_->parser ? impl_->parser->information() : nullptr;
      information && information->inventory) {
    const auto selected = impl_->parser->selection_info().selected_service;
    for (const auto &track : information->inventory->tracks) {
      const auto &d = track->data.description;
      if (d.kind != KIRINO_MEDIA_VIDEO || d.service.value != selected.value)
        continue;
      if (const auto format = impl_->video_formats.find(d.track.value);
          format != impl_->video_formats.end() && format->second.revision == d.revision)
        value.decode = value.display = format->second.value.capability;
      break;
    }
  }
  return value;
}

// A byte seek starts a new acquisition: the parser, analysis feed and raw
// index restart at the new position, and the old runs end. Signalling and a
// random-access unit must be reacquired before media continues.
std::optional<int64_t> MMTDemux::timeline_origin() const noexcept {
  return impl_->parser ? impl_->parser->timeline_origin() : std::nullopt;
}

KirinoStatus MMTDemux::seek_byte(uint64_t requested, KirinoByteSeekResult &out) {
  if (!impl_->parser)
    return KIRINO_INVALID_DATA;
  const auto info = impl_->reader.info();
  if (!info.finite || !info.seekable || !info.length_known || !info.length)
    return KIRINO_UNSUPPORTED;
  if (requested >= info.length || requested > uint64_t(INT64_MAX))
    return KIRINO_INVALID_DATA;
  impl_->pending.reset();
  // Later acquisitions are placed on the timeline of the first timed sample,
  // so read up to one when seeking straight after opening.
  // The skipped packets are never seen by the caller, so a pre-roll that cannot
  // reach one leaves the demux terminal rather than at an unseen position.
  for (unsigned skipped = 0; !impl_->parser->has_timeline_origin() && skipped < 4096; ++skipped) {
    KirinoPacket *head = nullptr;
    const auto read = next(&head);
    if (read == KIRINO_AGAIN)
      return read;
    if (read != KIRINO_OK) {
      if (impl_->terminal == KIRINO_OK)
        impl_->terminal = read;
      return read;
    }
    kirino_packet_release(head);
  }
  if (!impl_->parser->has_timeline_origin()) {
    if (impl_->terminal == KIRINO_OK)
      impl_->terminal = KIRINO_LIMIT;
    return KIRINO_LIMIT;
  }
  auto status = impl_->operation(false, [&] {
    const auto begin = byte_seek_begin(requested, impl_->config.max_recovery_bytes);
    const auto moved = impl_->reader.seek(int64_t(begin), KIRINO_SEEK_SET);
    if (moved.status != KIRINO_OK)
      return moved.status;
    if (impl_->bitrates)
      impl_->bitrates->clear();
    if (moved.actual_offset != int64_t(begin))
      return KIRINO_IO_ERROR;
    impl_->reader.seek_completed();
    KirinoObservationID observation{};
    const auto acquired = next_acquisition(*impl_->identity, observation);
    if (acquired != KIRINO_OK)
      return acquired;
    const auto reset = impl_->parser->reset(observation);
    if (reset != KIRINO_OK)
      return reset;
    impl_->invalidate_runs(KIRINO_RUN_END_SEEK_INVALIDATION);
    std::destroy_at(&impl_->index);
    std::construct_at(&impl_->index, impl_->budget);
    impl_->eof = false;
    impl_->observer_started = false;
    impl_->input_head = false;
    impl_->delivered_epoch = 0;
    impl_->head_components = {};
    impl_->head_count = 0;
    impl_->head_epoch = 0;
    impl_->head_breaks = 0;
    impl_->head_started = impl_->head_lost = false;
    impl_->last_clock.reset();
    impl_->head_binding_revision.reset();
    impl_->runs_finished = false;
    impl_->checked_inventory.reset();
    impl_->video_formats.clear();
    return KIRINO_OK;
  });
  if (status != KIRINO_OK)
    return status;
  KirinoPacket *first = nullptr;
  status = next(&first);
  if (status != KIRINO_OK)
    return status;
  impl_->pending.reset(first);
  out = {requested, byte_seek_begin(requested, impl_->config.max_recovery_bytes),
         first->view.pts.valid ? first->view.pts : first->view.dts};
  return KIRINO_OK;
}

// Run ids are issued in order, so any issued id that is not open is closed,
// whether or not the bounded inventory still lists it.
KirinoStatus MMTDemux::seal_run(uint64_t id) {
  for (const auto &run : impl_->open_runs)
    if (run->view.run_id == id)
      return KIRINO_INVALID_DATA;
  return id && id < impl_->next_run_id ? KIRINO_OK : KIRINO_INVALID_DATA;
}

KirinoStatus MMTDemux::poll_run_end(KirinoDemuxRunEnd &out) {
  if (impl_->run_ends.empty())
    return KIRINO_AGAIN;
  out = impl_->run_ends.front();
  impl_->run_ends.pop_front();
  return KIRINO_OK;
}

KirinoStatus MMTDemux::run_buffer_info(uint64_t id, KirinoDemuxRunBufferInfo &out) const {
  const auto describe = [&](const Run &run) {
    out = {run.mmt_configuration ? run.mmt_configuration->storage_bytes() : 0,
           0,
           0,
           -1,
           -1,
           0,
           run.retired,
           run.sealing,
           run.closed};
    return KIRINO_OK;
  };
  for (const auto &run : impl_->open_runs)
    if (run->view.run_id == id)
      return describe(*run);
  for (const auto &run : impl_->closed_runs)
    if (run.id == id) {
      if (const auto owner = run.owner.lock())
        return describe(*owner);
      break;
    }
  if (!id || id >= impl_->next_run_id)
    return KIRINO_INVALID_DATA;
  out = {0, 0, 0, -1, -1, 0, true, true, true};
  return KIRINO_OK;
}

KirinoStatus MMTDemux::set_run_buffer_limit(uint64_t id, uint64_t max_bytes) const {
  for (const auto &run : impl_->open_runs) {
    if (run->view.run_id != id)
      continue;
    const auto configuration_bytes =
        run->mmt_configuration ? run->mmt_configuration->storage_bytes() : 0;
    return configuration_bytes <= max_bytes ? KIRINO_OK : KIRINO_LIMIT;
  }
  return KIRINO_INVALID_DATA;
}

size_t MMTDemux::run_count() {
  return impl_->open_runs.size() +
         size_t(std::count_if(impl_->closed_runs.begin(), impl_->closed_runs.end(),
                              [](const auto &run) { return !run.owner.expired(); }));
}

KirinoStatus MMTDemux::run_at(size_t index, KirinoDemuxRunView &out) {
  impl_->inventory_owner.reset();
  if (index < impl_->open_runs.size())
    impl_->inventory_owner = impl_->open_runs[index];
  else {
    index -= impl_->open_runs.size();
    for (const auto &run : impl_->closed_runs) {
      auto owner = run.owner.lock();
      if (!owner)
        continue;
      if (index-- == 0) {
        impl_->inventory_owner = std::move(owner);
        break;
      }
    }
  }
  if (!impl_->inventory_owner)
    return KIRINO_INVALID_DATA;
  out = impl_->inventory_owner->view;
  return KIRINO_OK;
}
} // namespace kirino::demux
