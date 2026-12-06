// SPDX-License-Identifier: MPL-2.0
#include "demux/demux_internal.hpp"
#include "si/si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <new>
#include <span>

namespace {
KirinoCodec codec_id(AVCodecID codec) {
  switch (codec) {
  case AV_CODEC_ID_MPEG2VIDEO:
    return KIRINO_CODEC_MPEG2VIDEO;
  case AV_CODEC_ID_H264:
    return KIRINO_CODEC_H264;
  case AV_CODEC_ID_HEVC:
    return KIRINO_CODEC_HEVC;
  case AV_CODEC_ID_AAC:
    return KIRINO_CODEC_AAC;
  case AV_CODEC_ID_AAC_LATM:
    return KIRINO_CODEC_AAC_LATM;
  case AV_CODEC_ID_ARIB_CAPTION:
    return KIRINO_CODEC_ARIB_CAPTION;
  default:
    return KIRINO_CODEC_UNKNOWN;
  }
}

KirinoMediaKind kind(AVCodecID codec) {
  switch (codec_id(codec)) {
  case KIRINO_CODEC_MPEG2VIDEO:
  case KIRINO_CODEC_H264:
  case KIRINO_CODEC_HEVC:
    return KIRINO_MEDIA_VIDEO;
  case KIRINO_CODEC_AAC:
  case KIRINO_CODEC_AAC_LATM:
    return KIRINO_MEDIA_AUDIO;
  case KIRINO_CODEC_ARIB_CAPTION:
    return KIRINO_MEDIA_CAPTION;
  default:
    return KIRINO_MEDIA_UNKNOWN;
  }
}

bool playable(const AVFormatContext *format, const AVProgram *program) {
  for (unsigned i = 0; i < program->nb_stream_indexes; ++i) {
    auto *parameters = format->streams[program->stream_index[i]]->codecpar;
    auto type = kind(parameters->codec_id);
    if ((type == KIRINO_MEDIA_VIDEO || type == KIRINO_MEDIA_AUDIO) &&
        avcodec_find_decoder(parameters->codec_id))
      return true;
  }
  return false;
}

std::optional<unsigned> hevc_probe_stream(const AVFormatContext &format, uint16_t service,
                                          kirino::demux::TsHevcProbeTarget target) {
  const auto programs = std::span(format.programs, format.nb_programs);
  const auto program = std::ranges::find(programs, service, &AVProgram::program_num);
  if (program == programs.end())
    return std::nullopt;
  const auto streams = std::span((*program)->stream_index, (*program)->nb_stream_indexes);
  const auto matches = [&](unsigned index) { return format.streams[index]->id == target.pid; };
  const auto stream = std::ranges::find_if(streams, matches);
  if (stream == streams.end() ||
      std::find_if(stream + 1, streams.end(), matches) != streams.end() ||
      format.streams[*stream]->codecpar->codec_id != AV_CODEC_ID_HEVC)
    return std::nullopt;
  return *stream;
}

struct StreamProbeOptions {
  std::vector<AVDictionary *> entries;

  ~StreamProbeOptions() {
    for (auto &entry : entries)
      av_dict_free(&entry);
  }
};

KirinoTime time_value(int64_t value, AVRational base, uint64_t epoch) {
  if (value == AV_NOPTS_VALUE || base.num <= 0 || base.den <= 0)
    return {0, 0, epoch, false};
  return {av_rescale_q(value, base, AVRational{1, base.den}), base.den, epoch, true};
}

struct Operation {
  kirino::SourceIO &io;

  Operation(kirino::SourceIO &source, uint64_t bytes, uint32_t milliseconds) : io(source) {
    io.begin(bytes, milliseconds);
  }

  ~Operation() { io.end(); }
};

int admit_compressed_storage(void *opaque, AVMediaType native_kind, int64_t projected) {
  auto &demux = *static_cast<KirinoDemux *>(opaque);
  const auto media_kind = native_kind == AVMEDIA_TYPE_VIDEO      ? KIRINO_MEDIA_VIDEO
                          : native_kind == AVMEDIA_TYPE_AUDIO    ? KIRINO_MEDIA_AUDIO
                          : native_kind == AVMEDIA_TYPE_SUBTITLE ? KIRINO_MEDIA_CAPTION
                                                                 : KIRINO_MEDIA_UNKNOWN;
  if (projected < 0)
    return AVERROR(ENOBUFS);
  return demux.admit_buffer(media_kind, uint64_t(projected)) == KIRINO_OK ? 0 : AVERROR(ENOBUFS);
}
} // namespace

KirinoStatus KirinoDemux::admit_buffer(KirinoMediaKind media_kind, uint64_t bytes,
                                       uint64_t new_run_bytes, const AVPacket *packet) {
  if (!config.buffer_admission)
    return KIRINO_OK;
  uint64_t packet_run_bytes = new_run_bytes;
  auto add = [&](uint64_t value) {
    if (value > UINT64_MAX - bytes)
      return false;
    bytes += value;
    return true;
  };
  if (!add(new_run_bytes))
    return KIRINO_LIMIT;
  for (const auto &run : runs)
    if (run->view.track.kind == media_kind) {
      if (!add(run->owned_bytes))
        return KIRINO_LIMIT;
      if (!run->closed)
        packet_run_bytes = std::max<uint64_t>(packet_run_bytes, run->owned_bytes);
    }
  for (const auto &closed : closed_runs)
    if (const auto run = closed.owner.lock();
        run && run->view.track.kind == media_kind && !add(run->owned_bytes))
      return KIRINO_LIMIT;
  if (packet) {
    if (!add(packet->buf ? uint64_t(packet->buf->size) : uint64_t(packet->size)))
      return KIRINO_LIMIT;
    for (int i = 0; i < packet->side_data_elems; ++i)
      if (!add(sizeof(AVPacketSideData)) || !add(packet->side_data[i].size))
        return KIRINO_LIMIT;
  }
  if (!add(sizeof(KirinoPacket) + sizeof(AVPacket) + uint64_t{64}) || !add(packet_run_bytes))
    return KIRINO_LIMIT;
  return config.buffer_admission(config.buffer_admission_context, media_kind, bytes) == KIRINO_OK
             ? KIRINO_OK
             : KIRINO_LIMIT;
}

KirinoDemux::KirinoDemux(const KirinoSource &source, const KirinoDemuxConfig *requested)
    : io(source), config(requested ? *requested : KirinoDemuxConfig{}),
      selection(kirino::selection::parse(config.selection)) {
  if (const auto *sid = std::get_if<kirino::selection::TSSid>(&selection))
    requested_sid = sid->value;
  if (config.dvr_clock) {
    dvr_binding = *config.dvr_clock;
    config.dvr_clock = nullptr;
  }
  if (config.observe_track_bitrates && config.inspection == KIRINO_INSPECTION_PLAYBACK)
    bitrates = std::make_unique<kirino::timing::TrackBitrates>();
  decode_times.fill(AV_NOPTS_VALUE);
  KirinoAnalysisConfig catalog_limits{};
  catalog_limits.max_parsed_bytes = catalog_limits.max_snapshot_bytes = 16 * 1024 * 1024;
  catalog_limits.max_snapshots = 32;
  catalog_budget = std::make_shared<kirino::analysis::Budget>(catalog_limits);
  if (!config.max_prepare_bytes)
    config.max_prepare_bytes = kirino::demux::default_prepare_bytes;
  if (!config.max_recovery_bytes)
    config.max_recovery_bytes = 8 * 1024 * 1024;
  if (!config.max_prepare_milliseconds)
    config.max_prepare_milliseconds = kirino::demux::default_prepare_milliseconds;
  if (!config.max_recovery_milliseconds)
    config.max_recovery_milliseconds = 5000;
}

KirinoDemux::KirinoDemux(KirinoInput &prepared, const KirinoDemuxConfig *requested)
    : KirinoDemux(kirino_input_source(&prepared), requested) {
  kirino_input_retain(&prepared);
  input.reset(&prepared);
}

KirinoDemux::~KirinoDemux() {
  if (auto programs = io.programs()) {
    programs->preparing_programs = false;
    programs->initial_programs.clear();
  }
  avformat_close_input(&format);
  if (avio) {
    av_freep(&avio->buffer);
    avio_context_free(&avio);
  }
}

KirinoStatus KirinoDemux::error(int result) const noexcept {
  if (result == AVERROR(ENOBUFS))
    return KIRINO_LIMIT;
  if (result == AVERROR(ENOMEM))
    return KIRINO_NO_MEMORY;
  auto state = io.status();
  if (state != KIRINO_OK && state != KIRINO_END)
    return state;
  if (result == AVERROR_EOF)
    return KIRINO_END;
  if (result == AVERROR(EAGAIN))
    return KIRINO_AGAIN;
  if (result == AVERROR(ENOSYS))
    return KIRINO_UNSUPPORTED;
  if (result == AVERROR_INVALIDDATA)
    return KIRINO_INVALID_DATA;
  return KIRINO_IO_ERROR;
}

AVProgram *KirinoDemux::selected() const noexcept {
  for (unsigned i = 0; i < format->nb_programs; ++i)
    if (format->programs[i]->program_num == selected_service)
      return format->programs[i];
  return nullptr;
}

KirinoStatus KirinoDemux::initialize(std::optional<kirino::demux::TsHevcProbeTarget> probe_target) {
  if (config.inspection != KIRINO_INSPECTION_PLAYBACK &&
      config.inspection != KIRINO_INSPECTION_HEADERS_ONLY)
    return KIRINO_INVALID_DATA;
  const auto started = std::chrono::steady_clock::now();
  if (!input) {
    KirinoInputConfig probe{};
    probe.max_probe_bytes = std::min<uint64_t>(config.max_prepare_bytes, 256 * 1024);
    probe.max_probe_milliseconds = config.max_prepare_milliseconds;
    if (config.observer)
      probe.identity = kirino_analysis_identity(config.observer);
    auto source = io.original_source();
    KirinoInput *created = nullptr;
    auto status = kirino_input_create(&source, &probe, &created);
    if (status != KIRINO_OK)
      return status;
    input.reset(created);
  }
  if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&selection)) {
    if (canonical->value.source.value != input->identity->id.value)
      return KIRINO_SOURCE_CHANGED;
    const auto transport = input->identity->catalog->service_transport(canonical->value);
    if (transport == KIRINO_TRANSPORT_UNKNOWN)
      return KIRINO_UNSUPPORTED;
    if (const auto key = input->identity->catalog->ts_service_key(canonical->value))
      requested_sid = key->sid;
  }
  auto probed = kirino_input_probe(input.get());
  KirinoInputInfo info{};
  kirino_input_info(input.get(), &info);
  if (probed != KIRINO_OK)
    return probed == KIRINO_END && info.observed_bytes ? KIRINO_UNSUPPORTED : probed;
  if (kirino_demux_input_support(&info) != KIRINO_DEMUX_INPUT_SUPPORTED)
    return KIRINO_UNSUPPORTED;
  const auto start_offset = input->cursor;
  if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&selection)) {
    const auto transport = input->identity->catalog->service_transport(canonical->value);
    if ((info.inner == KIRINO_INNER_TS && transport != KIRINO_TRANSPORT_TS) ||
        (info.inner == KIRINO_INNER_MMT && transport != KIRINO_TRANSPORT_MMT))
      return KIRINO_UNSUPPORTED;
  }
  if (info.outer == KIRINO_OUTER_TLV && info.inner == KIRINO_INNER_MMT) {
    // Only a TLV history reader positioned at its bootstrap opens MMT.
    if (dvr_binding && (dvr_binding->transport != KIRINO_DVR_TRANSPORT_TLV ||
                        start_offset != dvr_binding->bootstrap_begin))
      return KIRINO_UNSUPPORTED;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    if (elapsed >= config.max_prepare_milliseconds)
      return KIRINO_LIMIT;
    auto remaining = config;
    remaining.max_prepare_milliseconds -= static_cast<uint32_t>(elapsed);
    remaining.dvr_clock = dvr_binding ? &*dvr_binding : nullptr;
    auto retention = share_analysis_budget && catalog_budget ? catalog_budget->retained : nullptr;
    mmt = std::make_unique<kirino::demux::MMTDemux>(
        *input, remaining, kirino::mmt::Budget{{}, std::move(retention)}, bitrates.get());
    return mmt->initialize();
  }
  if (dvr_binding) {
    if (info.inner != KIRINO_INNER_TS ||
        !kirino::time::valid_dvr_clock(*dvr_binding, info.source, requested_sid) ||
        start_offset != dvr_binding->bootstrap_begin)
      return KIRINO_INVALID_DATA;
    requested_sid = dvr_binding->ts_service_id;
    if (config.selection.kind == KIRINO_SERVICE_AUTOMATIC)
      config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = requested_sid}};
    dvr_time.emplace(*dvr_binding);
  }
  if (config.observer) {
    if (!config.observer->ts())
      return KIRINO_UNSUPPORTED;
    KirinoAcquisitionSummary summary{};
    auto status = kirino_analysis_query(config.observer, &summary);
    if (status != KIRINO_OK || summary.observation.source.value != info.source.value)
      return KIRINO_INVALID_DATA;
    kirino_analysis_retain(config.observer);
    analysis.reset(config.observer);
  } else {
    KirinoAnalysisConfig requested{};
    requested.identity = input->identity;
    requested.observe_clock = config.inspection != KIRINO_INSPECTION_HEADERS_ONLY;
    requested.mode = KIRINO_ANALYSIS_CONTINUOUS;
    KirinoAnalysis *created = nullptr;
    auto status = kirino_analysis_create(&requested, &created);
    if (status != KIRINO_OK)
      return status;
    analysis.reset(created);
    if (requested_sid)
      kirino::timing::clock_attempt(*analysis->ts(),
                                    [&](auto &clock) { clock.select(requested_sid); });
  }
  if (config.recording_origin && !config.observer) {
    auto status = kirino_analysis_seed_recording_origin(analysis.get(), config.recording_origin);
    if (status != KIRINO_OK)
      return status;
  }
  if (dvr_binding && (!analysis->ts()->clocks || !analysis->ts()->clocks->seed_dvr(*dvr_binding)))
    return KIRINO_INVALID_DATA;
  io.attach(kirino_input_source(input.get()), analysis.get(), start_offset, share_analysis_budget,
            config.selection);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  if (elapsed >= config.max_prepare_milliseconds)
    return KIRINO_LIMIT;
  Operation operation(io, config.max_prepare_bytes,
                      config.max_prepare_milliseconds - uint32_t(elapsed));
  auto *buffer = static_cast<unsigned char *>(av_malloc(32768));
  if (!buffer)
    return KIRINO_NO_MEMORY;
  avio = avio_alloc_context(
      buffer, 32768, 0, &io,
      [](void *c, uint8_t *b, int n) { return static_cast<kirino::SourceIO *>(c)->read(b, n); },
      nullptr,
      [](void *c, int64_t n, int whence) {
        return static_cast<kirino::SourceIO *>(c)->seek(n, whence);
      });
  if (!avio) {
    av_free(buffer);
    return KIRINO_NO_MEMORY;
  }
  avio->seekable = io.info().seekable ? AVIO_SEEKABLE_NORMAL : 0;
  format = avformat_alloc_context();
  if (!format)
    return KIRINO_NO_MEMORY;
  format->pb = avio;
  format->max_streams = 256;
  format->flags |= AVFMT_FLAG_CUSTOM_IO;
  format->interrupt_callback = {
      [](void *c) { return static_cast<kirino::SourceIO *>(c)->interrupted() ? 1 : 0; }, &io};
  if (config.buffer_admission) {
    const auto status =
        avformat_set_compressed_buffer_admission(format, admit_compressed_storage, this);
    if (status < 0)
      return error(status);
  }
  // FFmpeg budgets compressed probe payload; AVIO budgets transport bytes,
  // including headers and retries. Leave headroom for sparse unknown PIDs.
  format->probesize =
      static_cast<int64_t>(std::clamp<uint64_t>(config.max_prepare_bytes / 4, 32, 1024 * 1024));
  // Media readiness must not wait for sparse unrelated data/subtitle streams.
  // Keep the caller's wall-clock/byte limits, with a short media probe
  // interval.
  format->max_analyze_duration =
      static_cast<int64_t>(std::min(config.max_prepare_milliseconds, 500u)) * 1000;
  format->duration_probesize =
      static_cast<int64_t>(std::min<uint64_t>(config.max_prepare_bytes / 8, 256 * 1024));
  format->skip_estimate_duration_from_pts = 1;
  // Timing inspection consumes PES timestamps without waiting for codec guesses
  // on PIDs encountered before their PAT/PMT in an endpoint window.
  if (timing_inspection) {
    format->max_probe_packets = 1;
    // The tail probe preselects an offset. Its first packet may belong to a
    // late track with an unrelated timestamp.
    if (timestamp_offset90k)
      format->correct_ts_overflow = 0;
  }
  auto result = avformat_open_input(&format, nullptr, av_find_input_format("mpegts"), nullptr);
  if (result < 0)
    return io.status() == KIRINO_END ? KIRINO_END : error(result);
  if (config.inspection == KIRINO_INSPECTION_HEADERS_ONLY) {
    if (!timing_inspection)
      format->flags |= AVFMT_FLAG_NOPARSE;
    auto status = inspect_headers();
    if (status != KIRINO_OK)
      return status;
    if (std::holds_alternative<kirino::selection::Canonical>(selection) &&
        selection_info().acquisition.state != KIRINO_ACQUISITION_AVAILABLE)
      return KIRINO_UNSUPPORTED;
    if (catalog_inspection) {
      auto *initial = media_catalog();
      kirino_media_catalog_release(initial);
    }
    io.programs()->preparing_programs = false;
    io.programs()->initial_programs.clear();
    return KIRINO_OK;
  }
  {
    StreamProbeOptions options;
    if (probe_target) {
      if (const auto stream = hevc_probe_stream(*format, requested_sid, *probe_target)) {
        // The sample reader obtains its HEVC format from parameter sets.
        options.entries.resize(format->nb_streams);
        result = av_dict_set(&options.entries[*stream], "skip_frame", "all", 0);
        if (result < 0)
          return error(result);
      }
    }
    result = avformat_find_stream_info(format,
                                       options.entries.empty() ? nullptr : options.entries.data());
  }
  if (io.interrupted())
    return io.status();
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *program = format->programs[i];
    if ((!requested_sid || program->program_num == requested_sid) && playable(format, program)) {
      selected_service = static_cast<uint16_t>(program->program_num);
      kirino::timing::clock_attempt(*analysis->ts(),
                                    [&](auto &clock) { clock.select(selected_service); });
      KirinoPacket *first = nullptr;
      auto status = read_packet(&first);
      if (status != KIRINO_OK)
        return status;
      pending.reset(first);
      auto *initial = media_catalog();
      kirino_media_catalog_release(initial);
      io.programs()->preparing_programs = false;
      io.programs()->initial_programs.clear();
      return KIRINO_OK;
    }
  }
  if (result < 0)
    return error(result);
  return KIRINO_UNSUPPORTED;
}

KirinoServiceSelectionInfo KirinoDemux::selection_info() const {
  if (mmt)
    return mmt->selection_info();
  KirinoServiceSelectionInfo result{
      {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_INCOMPLETE}, {}, {}};
  if (!input)
    return result;
  result.observation.source = input->identity->id;
  const auto *programs = io.programs();
  if (!programs) {
    KirinoInputInfo classified{};
    kirino_input_info(input.get(), &classified);
    if (classified.state == KIRINO_INPUT_IDENTIFIED &&
        kirino_demux_input_support(&classified) != KIRINO_DEMUX_INPUT_SUPPORTED)
      result.acquisition = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
    if (const auto *canonical = std::get_if<kirino::selection::Canonical>(&selection))
      if (canonical->value.source.value == input->identity->id.value) {
        const auto transport = input->identity->catalog->service_transport(canonical->value);
        if (transport == KIRINO_TRANSPORT_UNKNOWN)
          result.acquisition = {KIRINO_ACQUISITION_STALE, 0};
        else if ((classified.inner == KIRINO_INNER_TS && transport != KIRINO_TRANSPORT_TS) ||
                 (classified.inner == KIRINO_INNER_MMT && transport != KIRINO_TRANSPORT_MMT))
          result.acquisition = {KIRINO_ACQUISITION_UNSUPPORTED, 0};
      }
    return result;
  }
  result.observation = programs->summary.observation;
  if (std::holds_alternative<kirino::selection::Canonical>(selection))
    return programs->summary.selection;
  const auto sid = selected_service ? selected_service : requested_sid;
  return programs->service_selection(sid);
}

KirinoStatus KirinoDemux::next(KirinoPacket **output) {
  if (mmt)
    return mmt->next(output, read_timeout_milliseconds());
  if (config.inspection == KIRINO_INSPECTION_HEADERS_ONLY)
    return KIRINO_UNSUPPORTED;
  if (io.interrupted())
    return io.status();
  if (selection_info().acquisition.state == KIRINO_ACQUISITION_STALE)
    return KIRINO_UNSUPPORTED;
  if (pending) {
    *output = pending.release();
    return KIRINO_OK;
  }
  Operation operation(io, config.max_recovery_bytes, read_timeout_milliseconds());
  return read_packet(output);
}

KirinoStatus KirinoDemux::map_packet_time(AVPacket &packet) {
  if (dvr_time)
    return KIRINO_OK;
  auto *stream = format->streams[packet.stream_index];
  if (stream->time_base.num != 1 || stream->time_base.den != 90000)
    return KIRINO_OK;
  const auto wanted = selected_service ? selected_service : requested_sid;
  bool member = false;
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *p = format->programs[i];
    if ((!wanted || p->program_num == wanted) &&
        std::find(p->stream_index, p->stream_index + p->nb_stream_indexes,
                  unsigned(packet.stream_index)) != p->stream_index + p->nb_stream_indexes)
      member = true;
  }
  if (!member)
    return KIRINO_OK;
  constexpr int64_t period = int64_t(1) << 33;
  if (!timestamp_offset90k) {
    if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO &&
        stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
      return KIRINO_OK;
    // Keep one source coordinate across FFmpeg's signed wrap cycle and seeks.
    const auto first = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
    if (first == AV_NOPTS_VALUE)
      return KIRINO_OK;
    int64_t offset = first < 0 && first > -period ? period : 0;
    KirinoRecordingOriginView origin{};
    if (analysis && kirino_analysis_query_recording_origin(analysis.get(), &origin) == KIRINO_OK &&
        origin.media_origin.valid) {
      const __int128 delta = __int128(origin.media_origin.value) * 90000 -
                             __int128(first) * origin.media_origin.timescale;
      const __int128 cycle = __int128(period) * origin.media_origin.timescale;
      const __int128 cycles = (delta >= 0 ? delta + cycle / 2 : delta - cycle / 2) / cycle;
      const __int128 mapped = cycles * period;
      if (mapped < INT64_MIN || mapped > INT64_MAX)
        return KIRINO_INVALID_DATA;
      offset = int64_t(mapped);
    }
    timestamp_offset90k = offset;
  }
  for (auto *value : {&packet.pts, &packet.dts}) {
    if (*value == AV_NOPTS_VALUE)
      continue;
    const __int128 mapped = __int128(*value) + *timestamp_offset90k;
    if (mapped <= INT64_MIN || mapped > INT64_MAX)
      return KIRINO_INVALID_DATA;
    *value = int64_t(mapped);
  }
  return KIRINO_OK;
}

KirinoStatus KirinoDemux::read_packet(KirinoPacket **output) {
  if (timing.media_ended)
    return KIRINO_END;
  auto packet = std::make_unique<KirinoPacket>();
  packet->native = av_packet_alloc();
  if (!packet->native)
    return KIRINO_NO_MEMORY;
  uint64_t skipped = 0;
  auto refresh = [&] {
    try {
      refresh_runs(packet->native);
      return true;
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_AGAIN)
        throw;
      return false;
    }
  };
  for (;;) {
    // Stream probing can rewind input with a roster from its later scan.
    // Establish the initial binding after the first actual playback read.
    if (!runs.empty())
      refresh();
    auto rc = read_sealed_packet(packet->native);
    if (rc == AVERROR(EAGAIN)) {
      acquire_begin();
      rc = av_read_frame(format, packet->native);
      acquire_end();
    }
    if (rc < 0) {
      if (rc == AVERROR_EOF) {
        timing.media_ended = true;
        for (auto &run : runs) {
          run->cutoff_offset = io.physical_position(avio_tell(avio));
          close_run(*run, KIRINO_RUN_END_SOURCE_END);
        }
      }
      return error(rc);
    }
    timing.media_ended = false;
    if (io.interrupted())
      return io.status();
    if (selection_info().acquisition.state == KIRINO_ACQUISITION_STALE)
      return KIRINO_UNSUPPORTED;
    catalog_position =
        std::max(io.physical_position(packet->native->pos), io.physical_position(avio_tell(avio)));
    auto run = refresh() ? packet_run(*packet->native) : nullptr;
    if (std::holds_alternative<kirino::selection::Canonical>(selection) &&
        selection_info().acquisition.state != KIRINO_ACQUISITION_AVAILABLE)
      run.reset();
    auto *stream = format->streams[packet->native->stream_index];
    if (run) {
      auto *native = packet->native;
      const auto base = AVRational{run->view.track.time_base_num, run->view.track.time_base_den};
      auto type = run->view.track.kind;
      if (const auto &transport = run->view.track.transport;
          dvr_time && transport.kind == KIRINO_TRANSPORT_TS &&
          transport.value.ts.service_id == dvr_binding->ts_service_id) {
        if (base.num != 1 || base.den != 90000)
          return KIRINO_UNSUPPORTED;
        kirino::time::TimestampInput stamp;
        if (native->pts != AV_NOPTS_VALUE)
          stamp.pts_ticks = native->pts;
        if (native->dts != AV_NOPTS_VALUE)
          stamp.dts_ticks = native->dts;
        if (native->duration > 0)
          stamp.duration_ticks = native->duration;
        kirino::time::TimestampOutput mapped;
        if (dvr_time->normalize(stamp, mapped) != kirino::time::NormalizeStatus::ok)
          return KIRINO_INVALID_DATA;
        native->pts = mapped.pts_ticks.value_or(AV_NOPTS_VALUE);
        native->dts = mapped.dts_ticks.value_or(AV_NOPTS_VALUE);
      }
      const auto mapped = map_packet_time(*native);
      if (mapped != KIRINO_OK)
        return mapped;
      auto stamp = native->dts != AV_NOPTS_VALUE ? native->dts : native->pts;
      if ((type == KIRINO_MEDIA_VIDEO || type == KIRINO_MEDIA_AUDIO) && stamp != AV_NOPTS_VALUE &&
          stream->id >= 0 && stream->id < 8192) {
        auto now = av_rescale_q(stamp, base, AVRational{1, 1000000});
        auto previous = decode_times[stream->id];
        if (previous != AV_NOPTS_VALUE && now < previous &&
            uint64_t(previous) - uint64_t(now) > 1000000) {
          ++epoch;
          invalidate_runs(KIRINO_RUN_END_SEEK_INVALIDATION);
          refresh_runs(packet->native);
          run = packet_run(*native);
          if (!run)
            return KIRINO_INVALID_DATA;
          decode_times.fill(AV_NOPTS_VALUE);
        }
        decode_times[stream->id] = now;
      }
      if (run->view.track.codec == KIRINO_CODEC_AAC && !run->retired)
        observe_audio_header(run->view.track.id, *native);
      observe_timing(*native);
      const auto &track = run->view.track;
      packet->view = {
          track.service,
          track.id,
          track.observation,
          track.configuration_revision,
          track.codec,
          time_value(native->pts, base, epoch),
          time_value(native->dts, base, epoch),
          time_value(native->duration > 0 ? native->duration : AV_NOPTS_VALUE, base, epoch),
          epoch,
          (native->flags & AV_PKT_FLAG_CORRUPT) != 0,
          native->data,
          static_cast<size_t>(native->size),
          io.physical_position(native->pos),
          (native->flags & AV_PKT_FLAG_KEY) != 0,
          next_decode_order++,
          false,
          false,
          0,
          0};
      packet->run = run;
      if (analysis->ts()->clocks && packet->view.physical_offset >= 0 &&
          native->pts != AV_NOPTS_VALUE && base.num == 1 && base.den == 90000) {
        auto root = analysis->ts()->clocks->packet_evidence(
            uint64_t(packet->view.physical_offset), uint16_t(stream->id),
            uint64_t(native->pts) & ((uint64_t(1) << 33) - 1));
        if (root && root->ts().sid == selected_service)
          packet->clock = kirino::timing::bind_packet_clock(std::move(root), packet->view.pts,
                                                            packet->view.duration, epoch);
      }
      *output = packet.release();
      return KIRINO_OK;
    }
    skipped += static_cast<uint64_t>(std::max(packet->native->size, 1));
    av_packet_unref(packet->native);
    if (skipped >= config.max_recovery_bytes) {
      io.set_status(KIRINO_LIMIT);
      return KIRINO_LIMIT;
    }
  }
}

std::unique_ptr<KirinoCatalog> KirinoDemux::catalog() {
  if (mmt)
    return mmt->catalog();
  auto result = std::make_unique<KirinoCatalog>();
  std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> metadata(
      media_catalog(), kirino_media_catalog_release);
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    const auto *program = format->programs[i];
    for (const auto &service : metadata->services)
      if (service.transport.kind == KIRINO_TRANSPORT_TS &&
          service.transport.value.ts.service_id == program->program_num)
        result->services.push_back({service.id, service.selected, service.transport});
    for (unsigned n = 0; n < program->nb_stream_indexes; ++n) {
      const auto *stream = format->streams[program->stream_index[n]];
      auto found =
          std::find_if(metadata->tracks.begin(), metadata->tracks.end(), [&](const auto &track) {
            return track.transport.kind == KIRINO_TRANSPORT_TS &&
                   track.transport.value.ts.service_id == program->program_num &&
                   track.transport.value.ts.pid == stream->id;
          });
      if (found == metadata->tracks.end())
        continue;
      const auto &metadata_track = *found;
      const auto *parameters = stream->codecpar;
      if (parameters->extradata_size > 0)
        result->configs.emplace_back(parameters->extradata,
                                     parameters->extradata + parameters->extradata_size);
      else
        result->configs.emplace_back();
      auto &data = result->configs.back();
      KirinoTrackView track{};
      track.id = metadata_track.id;
      track.service = metadata_track.service;
      track.observation = metadata->view.observation;
      track.transport = metadata_track.transport;
      track.codec = codec_id(parameters->codec_id);
      track.kind = kind(parameters->codec_id);
      track.framing = track.codec == KIRINO_CODEC_MPEG2VIDEO ? KIRINO_PAYLOAD_MPEG_ES
                      : track.codec == KIRINO_CODEC_H264 || track.codec == KIRINO_CODEC_HEVC
                          ? KIRINO_PAYLOAD_ANNEX_B
                      : track.codec == KIRINO_CODEC_AAC          ? KIRINO_PAYLOAD_AAC_ADTS
                      : track.codec == KIRINO_CODEC_AAC_LATM     ? KIRINO_PAYLOAD_AAC_LATM_LOAS
                      : track.codec == KIRINO_CODEC_ARIB_CAPTION ? KIRINO_PAYLOAD_B24_PES
                                                                 : KIRINO_PAYLOAD_UNKNOWN;
      track.caption_format = metadata_track.caption_format;
      track.caption_profile = metadata_track.caption_profile;
      track.caption_plane = metadata_track.caption_plane;
      track.time_base_num = stream->time_base.num;
      track.time_base_den = stream->time_base.den;
      track.codec_config = data.empty() ? nullptr : data.data();
      track.codec_config_size = data.size();
      for (const auto &run : runs)
        if (!run->closed && run->view.track.id.value == track.id.value &&
            run->view.track.id.source.value == track.id.source.value)
          track.configuration_revision = run->view.run_id;
      result->tracks.push_back(track);
    }
  }
  result->view = {result->services.data(),
                  result->services.size(),
                  result->tracks.data(),
                  result->tracks.size(),
                  metadata->view.selected_service,
                  metadata->view.observation,
                  epoch};
  return result;
}

bool KirinoDemux::catalog_changed(const KirinoCatalog &snapshot) const noexcept {
  if (mmt)
    return mmt->catalog_changed(snapshot);
  if (!media_cache || snapshot.view.epoch != epoch ||
      snapshot.view.selected_service.source.value !=
          media_cache->view.selected_service.source.value ||
      snapshot.view.selected_service.value != media_cache->view.selected_service.value ||
      snapshot.view.observation.source.value != media_cache->view.observation.source.value ||
      snapshot.view.observation.acquisition_epoch !=
          media_cache->view.observation.acquisition_epoch)
    return true;
  const auto *program = selected();
  if (!program)
    return true;
  size_t count = 0;
  for (const auto &track : snapshot.tracks)
    if (track.transport.kind == KIRINO_TRANSPORT_TS &&
        track.transport.value.ts.service_id == selected_service)
      ++count;
  if (count != program->nb_stream_indexes)
    return true;
  for (unsigned n = 0; n < program->nb_stream_indexes; ++n) {
    const auto *stream = format->streams[program->stream_index[n]];
    auto found =
        std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(), [&](const auto &track) {
          return track.transport.kind == KIRINO_TRANSPORT_TS &&
                 track.transport.value.ts.service_id == selected_service &&
                 track.transport.value.ts.pid == stream->id;
        });
    const auto metadata = std::find_if(
        media_cache->tracks.begin(), media_cache->tracks.end(), [&](const auto &track) {
          return track.transport.kind == KIRINO_TRANSPORT_TS &&
                 track.transport.value.ts.service_id == selected_service &&
                 track.transport.value.ts.pid == stream->id;
        });
    if (found == snapshot.tracks.end() || metadata == media_cache->tracks.end() ||
        found->id.source.value != metadata->id.source.value ||
        found->id.value != metadata->id.value ||
        found->codec != codec_id(stream->codecpar->codec_id) ||
        found->kind != kind(stream->codecpar->codec_id) ||
        found->time_base_num != stream->time_base.num ||
        found->time_base_den != stream->time_base.den)
      return true;
  }
  return false;
}

KirinoStatus KirinoDemux::seek(KirinoTime requested, KirinoTime *actual,
                               uint32_t lookup_milliseconds, SeekIO seek_io) {
  if (mmt)
    return KIRINO_UNSUPPORTED;
  if (config.inspection == KIRINO_INSPECTION_HEADERS_ONLY)
    return KIRINO_UNSUPPORTED;
  if (io.interrupted())
    return io.status();
  if (!io.info().seekable)
    return KIRINO_UNSUPPORTED;
  if (!requested.valid || requested.timescale <= 0 || requested.value < 0)
    return KIRINO_INVALID_DATA;

  struct RestoreDirectIO {
    AVIOContext *context;
    int direct;

    ~RestoreDirectIO() { context->direct = direct; }
  } restore{avio, avio->direct};

  if (seek_io == SeekIO::direct)
    avio->direct = 1;
  timing.sought = true;
  Operation operation(io, config.max_recovery_bytes,
                      lookup_milliseconds ? lookup_milliseconds : config.max_recovery_milliseconds);
  auto target = av_rescale_q(requested.value, AVRational{1, requested.timescale}, AV_TIME_BASE_Q);
  if (timestamp_offset90k) {
    const auto offset = av_rescale_q(*timestamp_offset90k, AVRational{1, 90000}, AV_TIME_BASE_Q);
    const __int128 mapped = __int128(target) - offset;
    if (mapped < INT64_MIN || mapped > INT64_MAX)
      return KIRINO_INVALID_DATA;
    target = int64_t(mapped);
  }
  io.programs()->preparing_programs = true;
  auto rc = avformat_seek_file(format, -1, INT64_MIN, target, target, AVSEEK_FLAG_BACKWARD);
  if (rc < 0)
    return error(rc);
  avformat_flush(format);
  io.seek_completed();
  invalidate_seek();
  KirinoPacket *first = nullptr;
  auto status = read_packet(&first);
  if (status != KIRINO_OK)
    return status;
  pending.reset(first);
  auto *updated = media_catalog();
  kirino_media_catalog_release(updated);
  io.programs()->preparing_programs = false;
  io.programs()->initial_programs.clear();
  *actual = first->view.pts.valid ? first->view.pts : first->view.dts;
  return KIRINO_OK;
}

extern "C" void kirino_demux_suspend_read_deadline(KirinoDemux *demux, bool suspended) {
  if (demux) {
    if (demux->mmt) {
      demux->mmt->suspend_deadline(suspended);
      return;
    }
    demux->suspend_acquisition(suspended);
    demux->io.suspend_deadline(suspended);
  }
}

void KirinoDemux::invalidate_seek() {
  if (bitrates)
    bitrates->clear();
  ++epoch;
  for (auto &stream : timing.streams) {
    if (stream.normalizer)
      stream.normalizer->reset();
    stream.previous_dts = INT64_MIN;
    stream.native_epoch = epoch;
  }
  timing.media_ended = false;
  invalidate_runs(KIRINO_RUN_END_SEEK_INVALIDATION);
  pending.reset();
  decode_times.fill(AV_NOPTS_VALUE);
}
