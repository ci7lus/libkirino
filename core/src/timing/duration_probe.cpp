// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "demux/adts_inspection.hpp"
#include "demux/demux_internal.hpp"
#include "si/si_internal.hpp"
#include <algorithm>
#include <chrono>
#include <limits>
using Clock = std::chrono::steady_clock;

namespace {
bool time_equal(KirinoTime a, KirinoTime b) {
  return a.value == b.value && a.timescale == b.timescale && a.epoch == b.epoch &&
         a.valid == b.valid;
}

bool same(KirinoRecordingTimeInfo a, KirinoRecordingTimeInfo b) {
  return a.source.value == b.source.value &&
         a.head_observation.acquisition_epoch == b.head_observation.acquisition_epoch &&
         a.tail_observation.acquisition_epoch == b.tail_observation.acquisition_epoch &&
         time_equal(a.duration, b.duration) && time_equal(a.observed_start, b.observed_start) &&
         time_equal(a.observed_end, b.observed_end) && a.confidence == b.confidence &&
         a.basis == b.basis && a.reason == b.reason && a.known_seek_range == b.known_seek_range &&
         a.time_seek_supported == b.time_seek_supported && a.origin_observed == b.origin_observed &&
         a.complete_input == b.complete_input && a.observed_begin == b.observed_begin &&
         a.observed_end_offset == b.observed_end_offset && a.read_bytes == b.read_bytes &&
         a.read_count == b.read_count && a.elapsed_milliseconds == b.elapsed_milliseconds &&
         a.probe_status == b.probe_status;
}

KirinoTime micros(int64_t value) { return {value, 1000000, 0, true}; }

std::optional<KirinoTime> span_between(int64_t first, int64_t last) {
  if (last <= first || (first < 0 && last > INT64_MAX + first))
    return std::nullopt;
  return micros(last - first);
}

KirinoRecordingTimeReason failure_reason(KirinoStatus status) {
  switch (status) {
  case KIRINO_CANCELLED:
    return KIRINO_TIME_CANCELLED;
  case KIRINO_SOURCE_CHANGED:
    return KIRINO_TIME_SOURCE_CHANGED;
  case KIRINO_UNSUPPORTED:
    return KIRINO_TIME_UNSUPPORTED_INPUT;
  case KIRINO_LIMIT:
    return KIRINO_TIME_BYTE_LIMIT;
  case KIRINO_END:
  case KIRINO_OK:
    return KIRINO_TIME_INCOMPLETE;
  default:
    return KIRINO_TIME_IO_FAILURE;
  }
}

struct ProbeSource {
  kirino::InputReader reader;
  uint64_t phase_begin = 0, phase_limit = 0, phase_read_end = 0;
  bool phase_exhausted = false;

  ProbeSource(const KirinoSource &source, uint64_t bytes, uint64_t reads, uint32_t ms)
      : reader(source) {
    reader.begin(bytes, reads, ms);
  }

  ~ProbeSource() { reader.end(); }

  KirinoSource source() {
    return {this,
            [](void *p) { return static_cast<ProbeSource *>(p)->reader.info(); },
            [](void *p, uint8_t *out, size_t capacity) {
              auto &s = *static_cast<ProbeSource *>(p);
              auto used = s.reader.byte_count() - s.phase_begin;
              if (used >= s.phase_limit || s.reader.read_count() >= s.phase_read_end) {
                s.phase_exhausted = true;
                return KirinoReadResult{KIRINO_LIMIT, 0, 0};
              }
              return s.reader.read(out, size_t(std::min<uint64_t>(capacity, s.phase_limit - used)));
            },
            [](void *p, int64_t offset, KirinoSeekWhence whence) {
              return static_cast<ProbeSource *>(p)->reader.seek(offset, whence);
            },
            [](void *p) {
              // These child readers only interrupt their finite probe budget.
              // Caller cancellation targets the original source directly.
              auto &reader = static_cast<ProbeSource *>(p)->reader;
              reader.set_status(KIRINO_LIMIT);
              reader.cancel();
            },
            [](void *) {},
            [](void *) {}};
  }
};
} // namespace

void KirinoDemux::observe_timing(const AVPacket &packet) {
  if (packet.stream_index < 0 || unsigned(packet.stream_index) >= format->nb_streams ||
      size_t(packet.stream_index) >= timing.streams.size()) {
    timing.invalid = true;
    return;
  }
  auto *stream = format->streams[packet.stream_index];
  if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO &&
      stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
    return;
  const auto wanted = selected_service ? selected_service : config.service_id;
  AVProgram *program = nullptr;
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *p = format->programs[i];
    if (wanted && p->program_num != wanted)
      continue;
    if (std::find(p->stream_index, p->stream_index + p->nb_stream_indexes,
                  unsigned(packet.stream_index)) != p->stream_index + p->nb_stream_indexes) {
      program = p;
      break;
    }
  }
  if (!program)
    return;
  const auto service = uint16_t(program->program_num);
  if (timing.service && timing.service != service)
    return;
  timing.service = service;
  std::array<kirino::timing::RecordingObservation::Member, 256> members{};
  size_t count = 0;
  for (unsigned i = 0; i < program->nb_stream_indexes; ++i) {
    auto *member = format->streams[program->stream_index[i]];
    const auto kind = member->codecpar->codec_type;
    if (kind != AVMEDIA_TYPE_VIDEO && kind != AVMEDIA_TYPE_AUDIO)
      continue;
    if (count == members.size()) {
      timing.invalid = true;
      return;
    }
    members[count++] = {member->id, member->codecpar->codec_id, kind, member->time_base.num,
                        member->time_base.den};
  }
  std::sort(members.begin(), members.begin() + count);
  if (timing.member_count && (timing.member_count != count || members != timing.members))
    timing.discontinuous = true;
  timing.members = members;
  timing.member_count = count;
  if (program->pcr_pid >= 0 && program->pcr_pid < 0x1fff) {
    if (timing.pcr_pid >= 0 && timing.pcr_pid != program->pcr_pid)
      timing.discontinuous = true;
    timing.pcr_pid = program->pcr_pid;
  }
  auto &t = timing.streams[size_t(packet.stream_index)];
  if (stream->time_base.num <= 0 || stream->time_base.den <= 0) {
    timing.invalid = true;
    return;
  }
  if (!t.normalizer)
    t.normalizer.emplace(kirino::time::TimestampConfig{
        {uint32_t(stream->time_base.num), uint32_t(stream->time_base.den)}, 33});
  kirino::time::TimestampInput input;
  if (packet.pts != AV_NOPTS_VALUE)
    input.pts_ticks = packet.pts;
  if (packet.dts != AV_NOPTS_VALUE)
    input.dts_ticks = packet.dts;
  if (packet.duration > 0)
    input.duration_ticks = packet.duration;
  input.discontinuity = t.seen && t.native_epoch != epoch;
  if (input.discontinuity)
    timing.discontinuous = true;
  kirino::time::TimestampOutput out;
  if (t.normalizer->normalize(input, out) != kirino::time::NormalizeStatus::ok) {
    timing.invalid = true;
    return;
  }
  auto dts = out.dts_us ? out.dts_us : out.pts_us;
  if (dts && t.previous_dts != INT64_MIN && *dts < t.previous_dts &&
      uint64_t(t.previous_dts) - uint64_t(*dts) > 1000000)
    timing.discontinuous = true;
  if (dts)
    t.previous_dts = *dts;
  t.service = service;
  t.native_epoch = epoch;
  if (!out.pts_us) {
    t.complete_times = false;
    return;
  }
  t.seen = true;
  auto end = *out.pts_us;
  auto duration = out.duration_us;
  if (!duration && stream->codecpar->codec_id == AV_CODEC_ID_AAC && packet.size > 0)
    duration = kirino::demux::adts_duration({packet.data, size_t(packet.size)});
  if (duration && *duration > 0 && end <= INT64_MAX - *duration)
    end += *duration;
  else
    t.complete_times = false;
  t.first = std::min(t.first, *out.pts_us);
  t.last_end = std::max(t.last_end, end);
  ++timing.revision;
}

KirinoRecordingTimeInfo KirinoDemux::recording_time_info() const {
  KirinoRecordingTimeInfo out{};
  KirinoAcquisitionSummary summary{};
  if (analysis)
    kirino_analysis_query(analysis.get(), &summary);
  out.source = summary.observation.source;
  out.head_observation = summary.observation;
  auto info = io.info();
  out.time_seek_supported = info.finite && info.seekable;
  KirinoInputInfo input_info{};
  if (input)
    kirino_input_info(input.get(), &input_info);
  out.observed_begin = input_info.observed_begin;
  out.observed_end_offset = io.physical_cursor();
  out.origin_observed = input_info.observed_bytes > 0 && input_info.observed_begin == 0;
  out.complete_input = io.whole_resource_read() && timing.media_ended && !timing.sought;
  out.probe_status = io.status();
  int64_t first = INT64_MAX, last = INT64_MIN;
  bool all_times = true;
  size_t observed_streams = 0;
  for (const auto &t : timing.streams)
    if (t.service == (selected_service ? selected_service : timing.service) && t.normalizer) {
      ++observed_streams;
      if (!t.seen) {
        all_times = false;
        continue;
      }
      first = std::min(first, t.first);
      last = std::max(last, t.last_end);
      all_times &= t.complete_times;
    }
  // Duration and playback use the same head-media zero when it is established.
  KirinoRecordingOriginView origin{};
  if (analysis && kirino_analysis_query_recording_origin(analysis.get(), &origin) == KIRINO_OK &&
      origin.media_origin.valid)
    first = origin.media_origin.value;
  out.reason = KIRINO_TIME_NO_TIMESTAMPS;
  if (first != INT64_MAX && last > first) {
    out.observed_start = micros(first);
    out.observed_end = micros(last);
    out.reason = KIRINO_TIME_INCOMPLETE;
    auto duration = span_between(first, last);
    if (out.complete_input && all_times && observed_streams == timing.member_count &&
        !timing.discontinuous && !timing.invalid && duration) {
      out.duration = *duration;
      out.confidence = KIRINO_DURATION_CONFIRMED;
      out.basis = KIRINO_TIME_CONTINUOUS_MEDIA;
      out.reason = KIRINO_TIME_NO_REASON;
    }
  }
  if (timing.discontinuous || timing.invalid || timing.sought)
    out.reason = KIRINO_TIME_DISCONTINUITY;
  if (probed_time && probed_time->confidence >= out.confidence &&
      !(timing.discontinuous && probed_time->confidence == KIRINO_DURATION_ESTIMATED))
    out = *probed_time;
  out.time_seek_supported = info.finite && info.seekable;
  out.known_seek_range = out.confidence != KIRINO_DURATION_UNKNOWN && out.time_seek_supported &&
                         out.observed_start.valid && out.observed_start.value >= 0;
  if (io.status() == KIRINO_SOURCE_CHANGED) {
    out.duration = {};
    out.confidence = KIRINO_DURATION_UNKNOWN;
    out.known_seek_range = false;
    out.reason = KIRINO_TIME_SOURCE_CHANGED;
  }
  if (!time_cache || !same(out, *time_cache)) {
    out.revision = time_cache ? time_cache->revision + 1 : 1;
    time_cache = out;
  } else
    out.revision = time_cache->revision;
  return out;
}

extern "C" KirinoStatus kirino_demux_time_info(const KirinoDemux *d, KirinoRecordingTimeInfo *out) {
  if (out)
    *out = {};
  if (!d || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = d->recording_time_info();
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_recording_time_probe(const KirinoSource *source,
                                                    const KirinoRecordingProbeConfig *requested,
                                                    KirinoRecordingTimeInfo *out) {
  if (out)
    *out = {};
  if (!source || !out || !source->info || !source->read || !source->seek || !source->cancel ||
      !source->retain || !source->release)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    const auto started = Clock::now();
    auto c = requested ? *requested : KirinoRecordingProbeConfig{};
    if (c.observer) {
      KirinoAcquisitionSummary state{};
      if (kirino_analysis_query(c.observer, &state) != KIRINO_OK)
        return KIRINO_INVALID_DATA;
      out->source = state.observation.source;
      out->head_observation = state.observation;
    }
    out->reason = KIRINO_TIME_UNVERIFIED_INPUT;
    out->probe_status = KIRINO_UNSUPPORTED;
    if (!c.identity_verified)
      return KIRINO_UNSUPPORTED;
    auto source_info = source->info(source->context);
    if (!source_info.finite || !source_info.seekable || !source_info.length_known ||
        source_info.length > uint64_t(INT64_MAX)) {
      out->reason = KIRINO_TIME_RANGE_UNAVAILABLE;
      return KIRINO_UNSUPPORTED;
    }
    auto bytes = std::min<uint64_t>(c.max_bytes ? c.max_bytes : 1024 * 1024, 1024 * 1024);
    auto reads = std::min<uint64_t>(c.max_reads ? c.max_reads : 128, 128);
    auto ms = std::min(c.max_milliseconds ? c.max_milliseconds : 1000u, 1000u);
    std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> owner(
        nullptr, kirino_analysis_destroy);
    if (!c.observer) {
      KirinoAnalysisConfig config{};
      config.mode = KIRINO_ANALYSIS_CONTINUOUS;
      KirinoAnalysis *a = nullptr;
      auto status = kirino_analysis_create(&config, &a);
      if (status != KIRINO_OK)
        return status;
      owner.reset(a);
      c.observer = a;
    }
    KirinoAnalysisProgress progress{};
    KirinoAcquisitionSummary summary{};
    if (kirino_analysis_progress(c.observer, &progress) != KIRINO_OK ||
        kirino_analysis_query(c.observer, &summary) != KIRINO_OK || progress.input_bytes ||
        summary.finished || c.observer->config.mode != KIRINO_ANALYSIS_CONTINUOUS ||
        c.observer->program_authority)
      return KIRINO_INVALID_DATA;
    auto setup =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    if (setup >= ms) {
      out->reason = KIRINO_TIME_DEADLINE;
      out->elapsed_milliseconds = uint32_t(std::min<int64_t>(UINT32_MAX, setup));
      out->probe_status = KIRINO_LIMIT;
      return KIRINO_LIMIT;
    }
    ProbeSource budget(*source, bytes, reads, ms - uint32_t(setup));
    auto callbacks = budget.source();
    using Members = decltype(kirino::timing::RecordingObservation::members);
    Members head_members{}, tail_members{};
    std::optional<int64_t> timestamp_offset90k;
    auto phase = [&](uint64_t cap, uint64_t read_end, KirinoRecordingTimeInfo &value, int &pcr,
                     Members &members) {
      budget.phase_begin = budget.reader.byte_count();
      budget.phase_limit = cap;
      budget.phase_read_end = read_end;
      budget.phase_exhausted = false;
      auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
      if (elapsed >= ms)
        return KIRINO_LIMIT;
      KirinoDemuxConfig config{};
      config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
      config.observer = c.observer;
      config.service_id = c.service_id;
      config.max_prepare_bytes = cap;
      config.max_prepare_milliseconds = ms - uint32_t(elapsed) + 50;
      auto demux = std::make_unique<KirinoDemux>(callbacks, &config);
      demux->timestamp_offset90k = timestamp_offset90k;
      demux->timing_inspection = true;
      auto status = kirino::api::boundary([&] { return demux->initialize(); });
      if (status == KIRINO_OK) {
        for (size_t work = 0; work < 4096; ++work) {
          if (budget.reader.interrupted()) {
            status = budget.reader.status();
            break;
          }
          KirinoPacket *packet = nullptr;
          status = kirino::api::boundary([&] { return demux->read_packet(&packet); });
          kirino_packet_release(packet);
          if (status == KIRINO_INVALID_DATA)
            continue;
          if (status != KIRINO_OK)
            break;
          if (work == 4095)
            status = KIRINO_LIMIT;
        }
      }
      timestamp_offset90k = demux->timestamp_offset90k;
      value = demux->recording_time_info();
      if (status == KIRINO_LIMIT && demux->input) {
        KirinoInputInfo classification{};
        kirino_input_info(demux->input.get(), &classification);
        if (classification.end_reason == KIRINO_INPUT_END_BYTE_LIMIT)
          value.reason = KIRINO_TIME_BYTE_LIMIT;
      }
      pcr = demux->timing.pcr_pid;
      members = demux->timing.members;
      return status;
    };
    KirinoRecordingTimeInfo head{}, tail{};
    int head_pcr = -1, tail_pcr = -1;
    auto head_cap = source_info.length < bytes ? bytes : std::max<uint64_t>(1, bytes / 2);
    auto status =
        phase(head_cap, source_info.length < bytes ? reads : std::max<uint64_t>(1, reads / 2), head,
              head_pcr, head_members);
    *out = head;
    bool endpoints = false;
    if (status == KIRINO_LIMIT && !budget.reader.interrupted() &&
        budget.reader.byte_count() + 1 < bytes && budget.reader.read_count() + 1 < reads &&
        head.observed_start.valid && head.origin_observed) {
      auto allowance = bytes - budget.reader.byte_count();
      // The TS backend may seek back over its header probe. Reserve half the
      // remaining I/O budget for that reread and for observing actual EOF.
      const auto average =
          budget.reader.byte_count() / std::max<uint64_t>(1, budget.reader.read_count());
      const auto read_allowance = (reads - budget.reader.read_count() - 1) * average;
      auto tail_size = std::min(source_info.length,
                                std::max<uint64_t>(1, std::min(allowance, read_allowance) / 2));
      auto offset = source_info.length - tail_size;
      auto sought = budget.reader.seek(int64_t(offset), KIRINO_SEEK_SET);
      if (sought.status == KIRINO_OK && sought.actual_offset == int64_t(offset)) {
        KirinoObservationID observation{};
        auto epoch_status = kirino_analysis_begin_epoch(c.observer, offset, &observation);
        if (epoch_status != KIRINO_OK)
          return epoch_status;
        status = phase(allowance, reads, tail, tail_pcr, tail_members);
        if (head_members != tail_members || head_pcr != tail_pcr)
          out->reason = KIRINO_TIME_DISCONTINUITY;
        if ((status == KIRINO_END || status == KIRINO_LIMIT) && tail.observed_end.valid &&
            head.reason != KIRINO_TIME_DISCONTINUITY && tail.reason != KIRINO_TIME_DISCONTINUITY &&
            head_pcr >= 0 && head_pcr == tail_pcr && head_members == tail_members &&
            span_between(head.observed_start.value, tail.observed_end.value)) {
          *out = head;
          out->observed_end = tail.observed_end;
          out->observed_end_offset = tail.observed_end_offset;
          out->tail_observation = tail.head_observation;
          out->duration = *span_between(head.observed_start.value, tail.observed_end.value);
          out->confidence = KIRINO_DURATION_ESTIMATED;
          out->basis = KIRINO_TIME_BOUNDED_ENDPOINTS;
          out->reason = KIRINO_TIME_INCOMPLETE;
          out->complete_input = false;
          out->known_seek_range = head.time_seek_supported;
          endpoints = true;
        }
      } else
        status = sought.status == KIRINO_OK ? KIRINO_INVALID_DATA : sought.status;
    }
    if (!endpoints && out->confidence == KIRINO_DURATION_UNKNOWN &&
        out->reason != KIRINO_TIME_DISCONTINUITY)
      out->reason = failure_reason(status);
    out->source = summary.observation.source;
    out->read_bytes = budget.reader.byte_count();
    out->read_count = budget.reader.read_count();
    out->elapsed_milliseconds = uint32_t(std::min<int64_t>(
        UINT32_MAX,
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()));
    if (status == KIRINO_LIMIT) {
      if (out->elapsed_milliseconds >= ms)
        out->reason = KIRINO_TIME_DEADLINE;
      else if (budget.reader.read_count() >= reads ||
               (budget.phase_exhausted && budget.reader.read_count() >= budget.phase_read_end))
        out->reason = KIRINO_TIME_READ_LIMIT;
      else if (budget.reader.byte_count() >= bytes || budget.phase_exhausted ||
               out->reason == KIRINO_TIME_BYTE_LIMIT)
        out->reason = KIRINO_TIME_BYTE_LIMIT;
      else
        out->reason = KIRINO_TIME_RESOURCE_LIMIT;
    }
    out->probe_status = status;
    return status == KIRINO_END ? KIRINO_OK : status;
  });
}

extern "C" KirinoStatus kirino_demux_probe_time_info(KirinoDemux *demux, const KirinoSource *source,
                                                     const KirinoRecordingProbeConfig *requested) {
  if (!demux || !source)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto c = requested ? *requested : KirinoRecordingProbeConfig{};
    auto identity = kirino_analysis_identity(demux->analysis.get());
    std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer(
        nullptr, kirino_analysis_destroy);
    if (c.observer) {
      if (c.observer == demux->analysis.get() ||
          kirino_analysis_identity(c.observer)->id.value != identity->id.value)
        return KIRINO_INVALID_DATA;
    } else {
      KirinoAnalysisConfig a{};
      a.mode = KIRINO_ANALYSIS_CONTINUOUS;
      a.identity = identity;
      KirinoAnalysis *p = nullptr;
      auto status = kirino_analysis_create(&a, &p);
      if (status != KIRINO_OK)
        return status;
      observer.reset(p);
      c.observer = p;
    }
    c.service_id = demux->selected_service;
    KirinoRecordingTimeInfo result{};
    auto status = kirino_recording_time_probe(source, &c, &result);
    if (!result.source.value)
      result.source = identity->id;
    demux->probed_time = result;
    if (status == KIRINO_SOURCE_CHANGED)
      demux->io.set_status(KIRINO_SOURCE_CHANGED);
    return status;
  });
}
