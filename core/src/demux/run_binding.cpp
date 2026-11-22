// SPDX-License-Identifier: MPL-2.0
#include "demux/demux_internal.hpp"
#include "si/si_internal.hpp"
#include <algorithm>

namespace {
KirinoCodec codec(AVCodecID c) {
  switch (c) {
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

KirinoMediaKind kind(KirinoCodec c) {
  switch (c) {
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

uint8_t stream_type(KirinoCodec c) {
  switch (c) {
  case KIRINO_CODEC_MPEG2VIDEO:
    return 2;
  case KIRINO_CODEC_H264:
    return 0x1b;
  case KIRINO_CODEC_HEVC:
    return 0x24;
  case KIRINO_CODEC_AAC:
    return 0xf;
  case KIRINO_CODEC_AAC_LATM:
    return 0x11;
  case KIRINO_CODEC_ARIB_CAPTION:
    return 6;
  default:
    return 0;
  }
}

std::shared_ptr<kirino::demux::Run>
make_run(KirinoDemux &demux, const AVPacket *packet, uint64_t id, const AVStream &stream,
         const KirinoMediaTrackView &metadata, uint64_t epoch, uint64_t offset,
         const std::shared_ptr<kirino::demux::RunBudget> &budget) {
  auto &parameters = *stream.codecpar;
  if (parameters.extradata_size < 0 || parameters.extradata_size > 1024 * 1024)
    throw kirino::api::Error{KIRINO_LIMIT};
  const auto admitted = demux.admit_run_storage(stream, packet);
  if (admitted != KIRINO_OK)
    throw kirino::api::Error{admitted};
  auto run = std::make_shared<kirino::demux::Run>();
  if (parameters.extradata_size)
    run->configuration.assign(parameters.extradata,
                              parameters.extradata + parameters.extradata_size);
  run->owned_bytes = sizeof(kirino::demux::Run) + run->configuration.capacity();
  auto used = budget->bytes.load(std::memory_order_relaxed);
  do {
    if (run->owned_bytes > 16 * 1024 * 1024 - used)
      throw kirino::api::Error{KIRINO_LIMIT};
  } while (!budget->bytes.compare_exchange_weak(used, used + run->owned_bytes,
                                                std::memory_order_relaxed));
  run->budget = budget;
  run->stream_index = stream.index;
  auto c = codec(parameters.codec_id);
  auto &track = run->view.track;
  track.id = metadata.id;
  track.service = metadata.service;
  track.observation = demux.analysis->ts()->summary.observation;
  track.configuration_revision = id;
  track.transport = metadata.transport;
  track.codec = c;
  track.kind = kind(c);
  track.framing = c == KIRINO_CODEC_MPEG2VIDEO                       ? KIRINO_PAYLOAD_MPEG_ES
                  : c == KIRINO_CODEC_H264 || c == KIRINO_CODEC_HEVC ? KIRINO_PAYLOAD_ANNEX_B
                  : c == KIRINO_CODEC_AAC                            ? KIRINO_PAYLOAD_AAC_ADTS
                  : c == KIRINO_CODEC_AAC_LATM                       ? KIRINO_PAYLOAD_AAC_LATM_LOAS
                  : c == KIRINO_CODEC_ARIB_CAPTION                   ? KIRINO_PAYLOAD_B24_PES
                                                                     : KIRINO_PAYLOAD_UNKNOWN;
  track.caption_format = metadata.caption_format;
  track.caption_profile = metadata.caption_profile;
  track.caption_plane = metadata.caption_plane;
  track.time_base_num = stream.time_base.num;
  track.time_base_den = stream.time_base.den;
  track.codec_config = run->configuration.data();
  track.codec_config_size = run->configuration.size();
  run->view.run_id = id;
  run->view.epoch = epoch;
  run->view.observed_offset = offset;
  return run;
}
} // namespace

void KirinoDemux::acquire_begin() {
  acquisition_active = true;
  if (!acquisition_suspended)
    acquiring_since = std::chrono::steady_clock::now();
}

void KirinoDemux::acquire_end() {
  acquisition_active = false;
  if (acquiring_since) {
    acquisition_nanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - *acquiring_since)
                                   .count();
    acquiring_since.reset();
  }
}

void KirinoDemux::suspend_acquisition(bool suspended) {
  if (suspended == acquisition_suspended)
    return;
  if (suspended && acquiring_since) {
    acquisition_nanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - *acquiring_since)
                                   .count();
    acquiring_since.reset();
  } else if (!suspended && acquisition_active)
    acquiring_since = std::chrono::steady_clock::now();
  acquisition_suspended = suspended;
}

uint64_t KirinoDemux::acquisition_elapsed() const {
  auto total = acquisition_nanoseconds;
  if (acquiring_since)
    total += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                  *acquiring_since)
                 .count();
  return total / 1000000;
}

void KirinoDemux::close_run(kirino::demux::Run &run, KirinoDemuxRunEndReason reason) {
  if (run.closed)
    return;
  if (run_ends.size() >= 256)
    throw kirino::api::Error{KIRINO_LIMIT};
  run.closed = true;
  run.end_reason = reason;
  if (bitrates && reason != KIRINO_RUN_END_SOURCE_END)
    bitrates->retire(run.view);
  run_ends.push_back(
      {run.view.run_id, run.view.track.id, run.view.epoch, reason, run.cutoff_offset});
}

void KirinoDemux::collect_closed_runs() {
  inventory_owner.reset();
  std::erase_if(closed_runs, [&](const auto &run) {
    if (!run.owner.expired())
      return false;
    return !run.recyclable || avformat_forget_stream_retirement(format, run.stream_index) >= 0;
  });
}

size_t KirinoDemux::run_count() {
  collect_closed_runs();
  return runs.size() + std::count_if(closed_runs.begin(), closed_runs.end(),
                                     [](const auto &run) { return !run.owner.expired(); });
}

KirinoStatus KirinoDemux::run_at(size_t index, KirinoDemuxRunView *out) {
  inventory_owner.reset();
  if (index < runs.size())
    inventory_owner = runs[index];
  else {
    index -= runs.size();
    for (const auto &run : closed_runs) {
      auto owner = run.owner.lock();
      if (!owner)
        continue;
      if (index-- == 0) {
        inventory_owner = std::move(owner);
        break;
      }
    }
  }
  if (!inventory_owner)
    return KIRINO_INVALID_DATA;
  *out = inventory_owner->view;
  return KIRINO_OK;
}

void KirinoDemux::release_closed_run(uint64_t id) {
  collect_closed_runs();
  auto at =
      std::find_if(runs.begin(), runs.end(), [&](const auto &r) { return r->view.run_id == id; });
  if (at == runs.end())
    return;
  if (closed_runs.size() >= 256)
    throw kirino::api::Error{KIRINO_LIMIT};
  closed_runs.push_back(
      {id, (*at)->stream_index, (*at)->end_reason == KIRINO_RUN_END_PMT_CUTOFF, *at});
  runs.erase(at);
}

void KirinoDemux::invalidate_runs(KirinoDemuxRunEndReason reason) {
  audio_headers = {};
  ++audio_header_revision;
  int64_t buffered = 0, late = 0;
  if (avformat_stream_retirement_status(format, -1, &buffered, &late) >= 0)
    late_counter_origin = uint64_t(std::max<int64_t>(late, 0));
  for (auto &run : runs)
    close_run(*run, reason);
  runs.clear();
  closed_runs.clear();
  inventory_owner.reset();
}

KirinoStatus KirinoDemux::admit_run_storage(const AVStream &stream, const AVPacket *packet) {
  if (!config.buffer_admission)
    return KIRINO_OK;
  uint64_t buffered = 0;
  for (unsigned i = 0; i < format->nb_streams; ++i) {
    if (format->streams[i]->codecpar->codec_type != stream.codecpar->codec_type)
      continue;
    int64_t bytes = 0, late = 0;
    const auto result = avformat_stream_retirement_status(format, i, &bytes, &late);
    if (result < 0)
      return error(result);
    if (bytes < 0 || uint64_t(bytes) > UINT64_MAX - buffered)
      return KIRINO_LIMIT;
    buffered += uint64_t(bytes);
  }
  const auto run_bytes = sizeof(kirino::demux::Run) + uint64_t(stream.codecpar->extradata_size);
  const auto *incoming = packet && packet->size > 0 &&
                                 format->streams[packet->stream_index]->codecpar->codec_type ==
                                     stream.codecpar->codec_type
                             ? packet
                             : nullptr;
  return admit_buffer(kind(codec(stream.codecpar->codec_id)), buffered, run_bytes, incoming);
}

void KirinoDemux::refresh_runs(const AVPacket *packet) {
  collect_closed_runs();
  auto *current = media_catalog();
  std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> catalog(
      current, kirino_media_catalog_release);
  const auto &view = *kirino_media_catalog_view(current);
  std::vector<bool> retained(runs.size());
  const auto *program = selected();
  for (unsigned n = 0; program && n < program->nb_stream_indexes; ++n) {
    auto *stream = format->streams[program->stream_index[n]];
    auto c = codec(stream->codecpar->codec_id);
    if (c == KIRINO_CODEC_UNKNOWN)
      continue;
    const KirinoMediaTrackView *track = nullptr;
    for (size_t i = 0; i < view.track_count; ++i)
      if (view.tracks[i].transport.value.ts.service_id == selected_service &&
          view.tracks[i].transport.value.ts.pid == stream->id && view.tracks[i].codec == c)
        track = &view.tracks[i];
    if (!track)
      continue;
    bool found = false;
    for (size_t i = 0; i < runs.size(); ++i) {
      auto &run = *runs[i];
      if (run.stream_index != unsigned(stream->index) || run.closed)
        continue;
      if (run.view.track.id.source.value == track->id.source.value &&
          run.view.track.id.value == track->id.value && run.view.epoch == epoch &&
          run.view.track.codec == c && run.view.track.time_base_num == stream->time_base.num &&
          run.view.track.time_base_den == stream->time_base.den &&
          run.view.track.caption_format == track->caption_format &&
          run.view.track.caption_profile == track->caption_profile &&
          run.view.track.caption_plane == track->caption_plane) {
        retained[i] = true;
        run.retired = false;
        found = true;
        break;
      }
      // A mutable stream changed before the external seal boundary. Existing
      // recovery continues, while explicitly recording that old parser loss.
      run.cutoff_offset = io.physical_position(avio_tell(avio));
      close_run(run, KIRINO_RUN_END_AMBIGUOUS_REUSE);
    }
    if (!found) {
      if (runs.size() >= 256)
        throw kirino::api::Error{KIRINO_LIMIT};
      runs.push_back(make_run(*this, packet, next_run_id++, *stream, *track, epoch,
                              track->observed_offset, run_budget));
      retained.push_back(true);
    }
  }
  for (size_t i = 0; i < runs.size(); ++i)
    if (!retained[i] && !runs[i]->retired && !runs[i]->closed) {
      runs[i]->retired = true;
      if (bitrates)
        bitrates->retire(runs[i]->view);
      runs[i]->retirement_acquisition = acquisition_elapsed();
      runs[i]->retirement_offset = io.physical_position(avio_tell(avio));
    }
}

std::shared_ptr<kirino::demux::Run> KirinoDemux::packet_run(const AVPacket &packet) {
  for (auto it = runs.rbegin(); it != runs.rend(); ++it)
    if ((*it)->stream_index == unsigned(packet.stream_index) && !(*it)->closed)
      return *it;
  // Probe queues may contain media removed by a PMT parsed during preparation.
  // Bind only a unique historical public identity, with the stream's retained
  // codec. Offset alone is never used to infer an ambiguous codec incarnation.
  auto *stream = format->streams[packet.stream_index];
  auto c = codec(stream->codecpar->codec_id);
  if (c == KIRINO_CODEC_UNKNOWN)
    return {};
  KirinoMediaTrackView metadata{};
  auto &identity = metadata.id;
  uint64_t observed = 0;
  bool ambiguous = false;
  auto consider = [&](const kirino::analysis::ProgramPublication &p) {
    for (const auto &service : p.content->services) {
      if (service.transport.value.ts.service_id != selected_service)
        continue;
      for (size_t i = 0; i < service.component_count; ++i) {
        const auto &component = service.components[i];
        if (component.transport.value.ts.pid != stream->id ||
            component.transport.value.ts.stream_type != stream_type(c))
          continue;
        if (identity.value && (identity.source.value != component.id.source.value ||
                               identity.value != component.id.value))
          ambiguous = true;
        identity = component.id;
        metadata.service = service.id;
        metadata.transport.kind = KIRINO_TRANSPORT_TS;
        metadata.transport.value.ts = {
            service.details.ts.original_network_id,  service.transport.value.ts.transport_stream_id,
            service.transport.value.ts.service_id,   service.details.ts.pmt_pid,
            component.transport.value.ts.pid,        service.details.ts.has_original_network_id,
            component.transport.value.ts.stream_type};
        if (c == KIRINO_CODEC_ARIB_CAPTION) {
          metadata.caption_format = KIRINO_CAPTION_FORMAT_B24;
          metadata.caption_profile = stream->codecpar->profile == AV_PROFILE_ARIB_PROFILE_A
                                         ? KIRINO_CAPTION_PROFILE_A
                                     : stream->codecpar->profile == AV_PROFILE_ARIB_PROFILE_C
                                         ? KIRINO_CAPTION_PROFILE_C
                                         : KIRINO_CAPTION_PROFILE_UNKNOWN;
          metadata.caption_plane = component.has_component_tag && component.component_tag >= 0x38 &&
                                           component.component_tag <= 0x3f
                                       ? KIRINO_CAPTION_PLANE_SUPERIMPOSE
                                       : KIRINO_CAPTION_PLANE_CAPTION;
        }
        observed = component.observed_offset;
      }
    }
  };
  auto programs = io.programs();
  for (const auto &p : programs->program_history)
    consider(p);
  for (const auto &[sid, p] : programs->initial_programs) {
    (void)sid;
    consider(p);
  }
  if (ambiguous)
    throw kirino::api::Error{KIRINO_LIMIT};
  if (!identity.value)
    return {};
  // A closed stream cannot be resurrected by a late packet. PID reuse receives
  // a new AVStream from the supported dependency's PMT boundary instead.
  for (const auto &run : runs)
    if (run->stream_index == unsigned(packet.stream_index))
      return {};
  for (const auto &run : closed_runs)
    if (run.stream_index == unsigned(packet.stream_index))
      return {};
  if (runs.size() >= 256)
    throw kirino::api::Error{KIRINO_LIMIT};
  auto run =
      make_run(*this, &packet, next_run_id++, *stream, metadata, epoch, observed, run_budget);
  run->retired = true;
  run->retirement_acquisition = acquisition_elapsed();
  run->retirement_offset = io.physical_position(avio_tell(avio));
  runs.push_back(run);
  return run;
}

KirinoStatus KirinoDemux::seal_run(uint64_t id) {
  for (auto &run : runs)
    if (run->view.run_id == id) {
      if (run->closed || run->sealing)
        return KIRINO_OK;
      if (!run->retired)
        return KIRINO_INVALID_DATA;
      run->sealing = true;
      run->cutoff_offset = io.physical_position(avio_tell(avio));
      return KIRINO_OK;
    }
  for (const auto &run : closed_runs)
    if (run.id == id)
      return KIRINO_OK;
  return KIRINO_INVALID_DATA;
}

int KirinoDemux::read_sealed_packet(AVPacket *packet) {
  for (auto &run : runs) {
    if (!run->sealing || run->closed)
      continue;
    auto result = avformat_seal_stream(format, run->stream_index, packet);
    if (result == AVERROR_EOF) {
      close_run(*run, KIRINO_RUN_END_PMT_CUTOFF);
      continue;
    }
    return result;
  }
  return AVERROR(EAGAIN);
}

KirinoStatus KirinoDemux::run_buffer_info(uint64_t id, KirinoDemuxRunBufferInfo *out) {
  for (const auto &run : runs)
    if (run->view.run_id == id) {
      int64_t buffered = 0, late = 0;
      auto result = avformat_stream_retirement_status(format, run->stream_index, &buffered, &late);
      if (result < 0)
        return error(result);
      *out = {run->owned_bytes,
              uint64_t(std::max<int64_t>(buffered, 0)),
              uint64_t(std::max<int64_t>(late, 0)),
              io.physical_position(avio_tell(avio)),
              run->retirement_offset,
              run->retired ? acquisition_elapsed() - run->retirement_acquisition : 0,
              run->retired,
              run->sealing,
              run->closed};
      return KIRINO_OK;
    }
  for (const auto &run : closed_runs)
    if (run.id == id) {
      int64_t buffered = 0, late = 0;
      auto result = avformat_stream_retirement_status(format, run.stream_index, &buffered, &late);
      if (result < 0)
        return error(result);
      const auto owner = run.owner.lock();
      *out = {owner ? owner->owned_bytes : 0,
              uint64_t(std::max<int64_t>(buffered, 0)),
              uint64_t(std::max<int64_t>(late, 0)),
              io.physical_position(avio_tell(avio)),
              owner ? owner->retirement_offset : -1,
              0,
              true,
              true,
              true};
      return KIRINO_OK;
    }
  return KIRINO_INVALID_DATA;
}

KirinoStatus KirinoDemux::set_run_buffer_limit(uint64_t id, uint64_t bytes) {
  for (const auto &run : runs)
    if (run->view.run_id == id) {
      if (bytes < run->owned_bytes || bytes - run->owned_bytes < 64 * 1024 ||
          bytes - run->owned_bytes > INT64_MAX)
        return KIRINO_LIMIT;
      auto result = avformat_set_stream_buffer_limit(format, run->stream_index,
                                                     int64_t(bytes - run->owned_bytes));
      return result >= 0 ? KIRINO_OK : error(result);
    }
  return KIRINO_INVALID_DATA;
}
