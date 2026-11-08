// SPDX-License-Identifier: MPL-2.0
#include "api/status_boundary.hpp"
#include "demux/adts_inspection.hpp"
#include "demux/demux_internal.hpp"
#include "input/input_internal.hpp"
#include "si/si_internal.hpp"
#include "timing/timestamp_domain.hpp"
#include <algorithm>
#include <chrono>
#include <limits>
#include <span>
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
         a.complete_input == b.complete_input &&
         a.media_timeline_discontinuous == b.media_timeline_discontinuous &&
         a.observed_begin == b.observed_begin && a.observed_end_offset == b.observed_end_offset &&
         a.read_bytes == b.read_bytes && a.read_count == b.read_count &&
         a.elapsed_milliseconds == b.elapsed_milliseconds && a.probe_status == b.probe_status;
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

using Member = kirino::timing::RecordingObservation::Member;
using Members = decltype(kirino::timing::RecordingObservation::members);
using EndpointFailure = KirinoDemux::EndpointFailureEvidence;
enum class RosterEvidence { missing, partial, complete_current };

RosterEvidence selected_roster_evidence(const kirino::analysis::TSState &analysis,
                                        const AVFormatContext &format, const AVProgram &program,
                                        int64_t position) {
  if (!analysis.current_pat)
    return RosterEvidence::missing;
  const auto complete = [position](const kirino::analysis::Table &table) {
    if (position < 0 || table.published.empty() || table.invalid || table.conflict ||
        !table.pending.empty())
      return false;
    return std::all_of(table.published.begin(), table.published.end(),
                       [position](const auto &section) {
                         return section.second.completion_offset <= uint64_t(position);
                       });
  };
  const auto pat = analysis.tables.find(*analysis.current_pat);
  if (pat == analysis.tables.end() || !complete(pat->second))
    return RosterEvidence::partial;
  int pmt_pid = -1;
  for (const auto &[number, section] : pat->second.published) {
    const auto &value =
        std::get<kirino::broadcast::ProgramAssociationSection>(section.data->parsed);
    if (!value.current)
      return RosterEvidence::partial;
    for (auto [service, pid] : value.programs)
      if (service == program.program_num)
        pmt_pid = pid;
  }
  if (pmt_pid < 0 || pmt_pid != program.pmt_pid)
    return RosterEvidence::partial;
  bool found = false;
  for (const auto &[key, table] : analysis.tables) {
    if (key.id != 2 || key.pid != pmt_pid || key.extension != program.program_num)
      continue;
    if (!complete(table) || table.published_version != program.pmt_version)
      return RosterEvidence::partial;
    for (const auto &[number, section] : table.published) {
      const auto &value = std::get<kirino::broadcast::ProgramMapSection>(section.data->parsed);
      if (!value.current || value.pcr_pid != program.pcr_pid)
        return RosterEvidence::partial;
    }
    found = true;
  }
  if (!found)
    return RosterEvidence::partial;
  for (unsigned i = 0; i < program.nb_stream_indexes; ++i) {
    const auto *stream = format.streams[program.stream_index[i]];
    const auto kind = stream->codecpar->codec_type;
    if ((kind == AVMEDIA_TYPE_AUDIO || kind == AVMEDIA_TYPE_VIDEO) &&
        (stream->codecpar->codec_id == AV_CODEC_ID_NONE || stream->time_base.num <= 0 ||
         stream->time_base.den <= 0))
      return RosterEvidence::partial;
  }
  return RosterEvidence::complete_current;
}

void note_endpoint_failure(KirinoDemux &demux, EndpointFailure evidence) {
  if (demux.timing_inspection && evidence > demux.endpoint_failure)
    demux.endpoint_failure = evidence;
}

bool compatible_members(uint16_t before_service, int before_pcr, std::span<const Member> before,
                        uint16_t after_service, int after_pcr, std::span<const Member> after) {
  if (!before_service || before_service != after_service || before_pcr < 0 ||
      before_pcr >= 0x1fff || before_pcr != after_pcr)
    return false;
  bool continuing = false;
  for (const auto &member : before) {
    auto found = std::find_if(after.begin(), after.end(),
                              [&](const auto &other) { return member.pid == other.pid; });
    if (found != after.end()) {
      if (member != *found)
        return false;
      continuing = true;
    }
  }
  return continuing;
}

struct ObservedRange {
  int64_t first, end, first_physical_offset, last_physical_offset;
};

struct EndpointPhase {
  KirinoRecordingTimeInfo time{};
  uint16_t service = 0;
  int pcr = -1;
  int pmt_subscription_hint = -1;
  Members members{};
  size_t member_count = 0;
  bool media_ended = false;
  RosterEvidence roster_evidence = RosterEvidence::missing;
  EndpointFailure failure = EndpointFailure::none;
  std::optional<int64_t> timestamp_offset90k;
  std::array<std::optional<ObservedRange>, 256> observations{};

  std::span<const Member> roster() const { return std::span(members).first(member_count); }
};

constexpr int64_t kPtsWrapMicros = (int64_t(1) << 33) * 100 / 9;

struct EndpointJoin {
  std::optional<int64_t> end;
  bool discontinuous = false;
};

EndpointJoin continuing_end(const EndpointPhase &head, const EndpointPhase &tail) {
  EndpointJoin result;
  for (size_t h = 0; h < head.member_count; ++h) {
    if (!head.observations[h])
      continue;
    for (size_t t = 0; t < tail.member_count; ++t) {
      if (head.members[h] != tail.members[t] || !tail.observations[t])
        continue;
      const auto before = *head.observations[h];
      auto after = *tail.observations[t];
      // Each endpoint unwraps only its own packets, so a 33-bit wrap between
      // them appears as a regression of nearly the whole period.
      if (before.end - after.first > kPtsWrapMicros / 2) {
        after.first += kPtsWrapMicros;
        after.end += kPtsWrapMicros;
      }
      const bool overlaps = before.first_physical_offset >= 0 && before.last_physical_offset >= 0 &&
                            after.first_physical_offset >= 0 && after.last_physical_offset >= 0 &&
                            after.first_physical_offset <= before.last_physical_offset &&
                            after.last_physical_offset >= before.first_physical_offset;
      const auto regressed = [](int64_t previous, int64_t next) {
        return next < previous && uint64_t(previous) - uint64_t(next) > 1000000;
      };
      if (regressed(overlaps ? before.first : before.end, after.first) ||
          (overlaps && regressed(before.end, after.end)) ||
          (before.last_physical_offset >= 0 &&
           after.first_physical_offset > before.last_physical_offset && after.end < before.end))
        return {std::nullopt, true};
      result.end = result.end ? std::max(*result.end, after.end) : after.end;
    }
  }
  return result;
}

struct ProbeSource {
  kirino::InputReader reader;
  uint64_t phase_begin = 0, phase_limit = 0, phase_read_end = 0;
  uint64_t cursor = 0, window_begin = 0, window_end = 0;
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
              if (s.cursor < s.window_begin || s.cursor >= s.window_end) {
                if (s.cursor == s.reader.info().length)
                  return KirinoReadResult{KIRINO_END, 0, s.cursor};
                s.phase_exhausted = true;
                return KirinoReadResult{KIRINO_LIMIT, 0, s.cursor};
              }
              auto result = s.reader.read(
                  out, size_t(std::min<uint64_t>(
                           capacity, std::min(s.phase_limit - used, s.window_end - s.cursor))));
              if (result.status == KIRINO_OK && result.count) {
                if (result.physical_offset != s.cursor || result.count > s.window_end - s.cursor)
                  return KirinoReadResult{KIRINO_IO_ERROR, 0, s.cursor};
                s.cursor += result.count;
              }
              return result;
            },
            [](void *p, int64_t offset, KirinoSeekWhence whence) {
              auto &s = *static_cast<ProbeSource *>(p);
              auto result = s.reader.seek(offset, whence);
              if (result.status == KIRINO_OK)
                s.cursor = uint64_t(result.actual_offset);
              return result;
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

bool KirinoDemux::timing_endpoint_ready() const {
  if (timing.revision < 2 || !timing.service || timing.pcr_pid < 0 || timing.pcr_pid >= 0x1fff ||
      !timing.member_count || timing.invalid || timing.discontinuous)
    return false;
  for (const auto kind : {AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_VIDEO}) {
    bool advertised = false, observed = false;
    for (size_t m = 0; m < timing.member_count; ++m) {
      const auto &member = timing.members[m];
      if (member.codec == AV_CODEC_ID_NONE || member.numerator <= 0 || member.denominator <= 0)
        return false;
      advertised |= member.kind == kind;
    }
    for (unsigned i = 0; format && i < format->nb_streams && i < timing.streams.size(); ++i)
      observed |= format->streams[i]->codecpar->codec_type == kind && timing.streams[i].seen &&
                  timing.streams[i].service == timing.service;
    if (advertised && !observed)
      return false;
  }
  return true;
}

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
  const auto wanted = selected_service ? selected_service : requested_sid;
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
  const bool roster_changed = timing.member_count != count || members != timing.members;
  if (!timing.member_count) {
    timing.retained_member_count = count;
    for (size_t i = 0; i < count; ++i)
      timing.retained_members[i] = {members[i], std::nullopt};
  } else if (roster_changed) {
    auto begin = timing.retained_members.begin();
    auto end = begin + timing.retained_member_count;
    end = std::remove_if(begin, end, [&](const auto &retained) {
      return (!timing.membership_changed && !retained.end) ||
             std::find(members.begin(), members.begin() + count, retained.identity) ==
                 members.begin() + count;
    });
    timing.retained_member_count = size_t(end - begin);
    for (auto it = begin; it != end; ++it)
      it->end.reset();
  }
  if (timing.member_count && (roster_changed || timing.pcr_pid != program->pcr_pid)) {
    timing.membership_changed |= roster_changed;
    if (!compatible_members(timing.service, timing.pcr_pid,
                            std::span(timing.members).first(timing.member_count), service,
                            program->pcr_pid, std::span(members).first(count))) {
      timing.discontinuous = true;
      if (timing_inspection)
        note_endpoint_failure(*this, selected_roster_evidence(*analysis->ts(), *format, *program,
                                                              io.physical_position(packet.pos)) ==
                                             RosterEvidence::complete_current
                                         ? EndpointFailure::incompatible_roster
                                         : EndpointFailure::incomplete_roster);
    }
  }
  timing.members = members;
  timing.member_count = count;
  timing.pcr_pid = program->pcr_pid;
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
  if (input.discontinuity) {
    timing.discontinuous = true;
    note_endpoint_failure(*this, EndpointFailure::timestamp_discontinuity);
  }
  kirino::time::TimestampOutput out;
  if (t.normalizer->normalize(input, out) != kirino::time::NormalizeStatus::ok) {
    timing.invalid = true;
    note_endpoint_failure(*this, EndpointFailure::timestamp_discontinuity);
    return;
  }
  auto dts = out.dts_us ? out.dts_us : out.pts_us;
  if (dts && t.previous_dts != INT64_MIN && *dts < t.previous_dts &&
      uint64_t(t.previous_dts) - uint64_t(*dts) > 1000000) {
    timing.discontinuous = true;
    note_endpoint_failure(*this, EndpointFailure::timestamp_discontinuity);
  }
  if (dts)
    t.previous_dts = *dts;
  t.service = service;
  t.native_epoch = epoch;
  if (!out.pts_us) {
    t.complete_times = false;
    return;
  }
  const auto physical = io.physical_position(packet.pos);
  if (!t.seen)
    t.first_physical_offset = physical;
  t.last_physical_offset = physical;
  t.seen = true;
  if (!timing.membership_changed)
    timing.head_first = timing.head_first ? std::min(*timing.head_first, *out.pts_us) : *out.pts_us;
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
  const Member identity{stream->id, stream->codecpar->codec_id, stream->codecpar->codec_type,
                        stream->time_base.num, stream->time_base.den};
  for (size_t i = 0; i < timing.retained_member_count; ++i) {
    auto &retained = timing.retained_members[i];
    if (retained.identity == identity)
      retained.end = retained.end ? std::max(*retained.end, end) : end;
  }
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
  if (timing.membership_changed && timing.head_first)
    first = *timing.head_first;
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
        !timing.discontinuous && !timing.invalid && !timing.membership_changed && duration) {
      out.duration = *duration;
      out.confidence = KIRINO_DURATION_CONFIRMED;
      out.basis = KIRINO_TIME_CONTINUOUS_MEDIA;
      out.reason = KIRINO_TIME_NO_REASON;
    }
  }
  if (out.complete_input && out.origin_observed && out.observed_start.valid &&
      timing.membership_changed && !timing.discontinuous && !timing.invalid && !timing.sought) {
    int64_t retained_end = INT64_MIN;
    for (size_t i = 0; i < timing.retained_member_count; ++i)
      if (const auto end = timing.retained_members[i].end)
        retained_end = std::max(retained_end, *end);
    if (const auto duration = span_between(first, retained_end)) {
      out.observed_end = micros(retained_end);
      out.duration = *duration;
      out.confidence = KIRINO_DURATION_ESTIMATED;
      out.basis = KIRINO_TIME_BOUNDED_ENDPOINTS;
      out.reason = KIRINO_TIME_INCOMPLETE;
    }
  }
  if (timing.discontinuous || timing.invalid || timing.sought)
    out.reason = KIRINO_TIME_DISCONTINUITY;
  if (probed_time && probed_time->confidence >= out.confidence &&
      !(timing.discontinuous && probed_time->confidence == KIRINO_DURATION_ESTIMATED))
    out = *probed_time;
  out.media_timeline_discontinuous = timing.discontinuous || timing.invalid;
  out.time_seek_supported = info.finite && info.seekable;
  out.known_seek_range = out.confidence != KIRINO_DURATION_UNKNOWN && out.time_seek_supported &&
                         out.observed_start.valid && out.observed_start.value >= 0;
  if (io.status() == KIRINO_SOURCE_CHANGED) {
    out.duration = {};
    out.confidence = KIRINO_DURATION_UNKNOWN;
    out.known_seek_range = false;
    out.reason = KIRINO_TIME_SOURCE_CHANGED;
    out.media_timeline_discontinuous = true;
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
  if (d->mmt) {
    if (!d->probed_time)
      return KIRINO_UNSUPPORTED;
    *out = *d->probed_time;
    // Duration and playback use the same head-media zero once it exists.
    KirinoRecordingOriginView origin{};
    if (out->confidence != KIRINO_DURATION_UNKNOWN &&
        kirino_analysis_query_recording_origin(d->mmt->analysis(), &origin) == KIRINO_OK &&
        origin.media_origin.valid)
      if (const auto duration = span_between(origin.media_origin.value, out->observed_end.value)) {
        out->observed_start = micros(origin.media_origin.value);
        out->duration = *duration;
      }
    return KIRINO_OK;
  }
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
    if (!c.source_consistency_checked)
      return KIRINO_UNSUPPORTED;
    auto source_info = source->info(source->context);
    if (!source_info.finite || !source_info.seekable || !source_info.length_known ||
        source_info.length > uint64_t(INT64_MAX)) {
      out->reason = KIRINO_TIME_RANGE_UNAVAILABLE;
      return KIRINO_UNSUPPORTED;
    }
    auto bytes = std::min<uint64_t>(c.max_bytes ? c.max_bytes : KIRINO_RECORDING_PROBE_BYTES,
                                    KIRINO_RECORDING_PROBE_BYTES);
    auto reads = std::min<uint64_t>(c.max_reads ? c.max_reads : KIRINO_RECORDING_PROBE_READS,
                                    KIRINO_RECORDING_PROBE_READS);
    auto ms = std::min(c.max_milliseconds ? c.max_milliseconds
                                          : uint32_t(KIRINO_RECORDING_PROBE_MILLISECONDS),
                       uint32_t(KIRINO_RECORDING_PROBE_MILLISECONDS));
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
    if (!c.observer->ts())
      return KIRINO_UNSUPPORTED;
    if (kirino_analysis_progress(c.observer, &progress) != KIRINO_OK ||
        kirino_analysis_query(c.observer, &summary) != KIRINO_OK || progress.input_bytes ||
        summary.finished || c.observer->ts()->config.mode != KIRINO_ANALYSIS_CONTINUOUS ||
        c.observer->ts()->program_authority)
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
    auto phase = [&](uint64_t cap, uint64_t read_end, bool stop_at_head, EndpointPhase &endpoint,
                     uint64_t window_end, std::optional<int64_t> timestamp_offset90k) {
      budget.phase_begin = budget.reader.byte_count();
      budget.phase_limit = cap;
      budget.phase_read_end = read_end;
      budget.phase_exhausted = false;
      budget.window_begin = budget.cursor;
      budget.window_end = window_end;
      auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
      if (elapsed >= ms)
        return KIRINO_LIMIT;
      KirinoDemuxConfig config{};
      config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
      config.observer = c.observer;
      if (c.service_id)
        config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = c.service_id}};
      config.max_prepare_bytes = cap;
      config.max_prepare_milliseconds = ms - uint32_t(elapsed) + 50;
      auto demux = std::make_unique<KirinoDemux>(callbacks, &config);
      demux->timestamp_offset90k = timestamp_offset90k;
      demux->timing_inspection = true;
      demux->header_initial_packets = 65536;
      demux->catalog_inspection = false;
      auto status = kirino::api::boundary([&] { return demux->initialize(); });
      if (status == KIRINO_OK) {
        while (demux->header_packets_read < 65536) {
          if (budget.reader.interrupted()) {
            status = budget.reader.status();
            break;
          }
          status = kirino::api::boundary([&] { return demux->read_header_packet(); });
          if (status == KIRINO_INVALID_DATA)
            continue;
          if (status != KIRINO_OK)
            break;
          if (stop_at_head && demux->timing_endpoint_ready())
            break;
          if (demux->header_packets_read == 65536)
            status = KIRINO_LIMIT;
        }
      }
      if (demux->header_packets_read >= 65536 && status != KIRINO_END &&
          (status == KIRINO_OK || status == KIRINO_INVALID_DATA))
        status = KIRINO_LIMIT;
      endpoint.timestamp_offset90k = demux->timestamp_offset90k;
      endpoint.failure = demux->endpoint_failure;
      auto &value = endpoint.time;
      value = demux->recording_time_info();
      if (status == KIRINO_LIMIT && demux->input) {
        KirinoInputInfo classification{};
        kirino_input_info(demux->input.get(), &classification);
        if (classification.end_reason == KIRINO_INPUT_END_BYTE_LIMIT)
          value.reason = KIRINO_TIME_BYTE_LIMIT;
      }
      endpoint.media_ended = demux->timing.media_ended;
      endpoint.service = demux->timing.service;
      endpoint.pcr = demux->timing.pcr_pid;
      endpoint.members = demux->timing.members;
      endpoint.member_count = demux->timing.member_count;
      for (unsigned i = 0;
           demux->format && i < demux->format->nb_streams && i < demux->timing.streams.size();
           ++i) {
        const auto &observed = demux->timing.streams[i];
        if (!observed.seen || observed.service != endpoint.service)
          continue;
        const auto *stream = demux->format->streams[i];
        const Member member{stream->id, stream->codecpar->codec_id, stream->codecpar->codec_type,
                            stream->time_base.num, stream->time_base.den};
        for (size_t m = 0; m < endpoint.member_count; ++m)
          if (endpoint.members[m] == member)
            endpoint.observations[m] = {observed.first, observed.last_end,
                                        observed.first_physical_offset,
                                        observed.last_physical_offset};
      }
      int64_t last_position = -1;
      for (size_t m = 0; m < endpoint.member_count; ++m)
        if (endpoint.observations[m])
          last_position = std::max(last_position, endpoint.observations[m]->last_physical_offset);
      for (unsigned i = 0; demux->format && i < demux->format->nb_programs; ++i) {
        const auto *program = demux->format->programs[i];
        if (program->program_num == endpoint.service) {
          endpoint.pmt_subscription_hint = program->pmt_pid;
          endpoint.roster_evidence =
              selected_roster_evidence(*c.observer->ts(), *demux->format, *program, last_position);
        }
      }
      return status;
    };
    EndpointPhase head_phase{}, tail_phase{};
    auto &head = head_phase.time;
    const bool small = source_info.length <= KIRINO_RECORDING_COMPLETE_BYTES;
    const auto head_cap = small ? bytes : std::max<uint64_t>(1, bytes / 2);
    auto status = phase(
        head_cap, small ? reads : std::max<uint64_t>(1, reads / 2), !small, head_phase,
        std::min<uint64_t>(source_info.length, KIRINO_RECORDING_ENDPOINT_BYTES), std::nullopt);
    *out = head;
    bool endpoints = false;
    bool tail_missing_timestamps = false;
    if (!small && !head.complete_input && (status == KIRINO_OK || status == KIRINO_LIMIT) &&
        !budget.reader.interrupted() && head.observed_start.valid && head.origin_observed &&
        head.reason != KIRINO_TIME_DISCONTINUITY) {
      const auto maximum = std::min<uint64_t>(source_info.length, KIRINO_RECORDING_ENDPOINT_BYTES);
      auto tail_size = std::min<uint64_t>(maximum, KIRINO_RECORDING_INITIAL_TAIL_BYTES);
      while (budget.reader.byte_count() < bytes && budget.reader.read_count() < reads) {
        tail_missing_timestamps = false;
        const auto offset = source_info.length - tail_size;
        const auto sought = budget.reader.seek(-int64_t(tail_size), KIRINO_SEEK_END);
        if (sought.status != KIRINO_OK || sought.actual_offset != int64_t(offset)) {
          status = sought.status == KIRINO_OK ? KIRINO_INVALID_DATA : sought.status;
          break;
        }
        KirinoObservationID observation{};
        const auto epoch_status = kirino_analysis_begin_epoch(c.observer, offset, &observation);
        if (epoch_status != KIRINO_OK)
          return epoch_status;
        if (head_phase.pmt_subscription_hint >= 0 && head_phase.pmt_subscription_hint < 0x1fff) {
          const auto subscribed =
              c.observer->ts()->assembler.subscribe(uint16_t(head_phase.pmt_subscription_hint));
          if (subscribed != kirino::broadcast::TSSectionStatus::accepted &&
              subscribed != kirino::broadcast::TSSectionStatus::duplicate)
            return KIRINO_LIMIT;
          c.observer->ts()->pmt_pids.insert(uint16_t(head_phase.pmt_subscription_hint));
        }
        budget.cursor = offset;
        tail_phase = {};
        status = phase(bytes - budget.reader.byte_count(), reads, false, tail_phase,
                       source_info.length, head_phase.timestamp_offset90k);
        const auto &tail = tail_phase.time;
        const auto source_status = budget.reader.status();
        if (source_status != KIRINO_OK && source_status != KIRINO_END) {
          status = source_status;
          break;
        }
        if (status != KIRINO_OK && status != KIRINO_END && status != KIRINO_INVALID_DATA &&
            status != KIRINO_UNSUPPORTED)
          break;
        if (tail_phase.failure >= EndpointFailure::incompatible_roster) {
          out->reason = KIRINO_TIME_DISCONTINUITY;
          break;
        }
        const bool complete_roster =
            tail_phase.roster_evidence == RosterEvidence::complete_current &&
            tail_phase.failure != EndpointFailure::incomplete_roster;
        const bool compatible =
            tail_phase.failure != EndpointFailure::incomplete_roster &&
            compatible_members(head_phase.service, head_phase.pcr, head_phase.roster(),
                               tail_phase.service, tail_phase.pcr, tail_phase.roster());
        const auto joined = continuing_end(head_phase, tail_phase);
        tail_missing_timestamps = !tail.observed_start.valid;
        if (joined.discontinuous ||
            (complete_roster && ((!compatible && tail_phase.member_count) ||
                                 tail.reason == KIRINO_TIME_DISCONTINUITY))) {
          out->reason = KIRINO_TIME_DISCONTINUITY;
          break;
        }
        if (status == KIRINO_END && tail_phase.media_ended && compatible && joined.end &&
            head.reason != KIRINO_TIME_DISCONTINUITY && tail.reason != KIRINO_TIME_DISCONTINUITY &&
            span_between(head.observed_start.value, *joined.end)) {
          *out = head;
          out->observed_end = micros(*joined.end);
          out->observed_end_offset = tail.observed_end_offset;
          out->tail_observation = tail.head_observation;
          out->duration = *span_between(head.observed_start.value, *joined.end);
          out->confidence = KIRINO_DURATION_ESTIMATED;
          out->basis = KIRINO_TIME_BOUNDED_ENDPOINTS;
          out->reason = KIRINO_TIME_INCOMPLETE;
          out->complete_input = false;
          out->known_seek_range = head.time_seek_supported;
          endpoints = true;
          break;
        }
        if (tail_size == maximum)
          break;
        tail_size = std::min(maximum, tail_size * 2);
      }
      if (!endpoints && out->reason != KIRINO_TIME_DISCONTINUITY &&
          (budget.reader.byte_count() >= bytes || budget.reader.read_count() >= reads))
        status = KIRINO_LIMIT;
    }
    if (!endpoints && out->confidence == KIRINO_DURATION_UNKNOWN &&
        out->reason != KIRINO_TIME_DISCONTINUITY)
      out->reason = tail_missing_timestamps ? KIRINO_TIME_NO_TIMESTAMPS : failure_reason(status);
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

namespace {
// MMT timestamps are NTP-based, so an endpoint estimate needs no wrap or
// offset alignment: a tail demux that continues the head's media timeline
// reports times directly comparable with the head's. BS8K repeats its full
// TLV context about every 5 MB, so the tail window starts at 8 MiB and
// doubles once.
struct MMTEndpoint {
  KirinoStatus status = KIRINO_OK;
  std::optional<int64_t> first, last, timeline;
  KirinoObservationID observation{};
};

MMTEndpoint read_mmt_endpoint(ProbeSource &budget, const KirinoSource &callbacks,
                              KirinoDemux &demux, uint64_t begin, uint64_t end,
                              std::optional<int64_t> timeline, Clock::time_point deadline) {
  MMTEndpoint out;
  budget.phase_begin = budget.reader.byte_count();
  budget.phase_limit = end - begin;
  budget.phase_read_end = UINT64_MAX;
  budget.window_begin = begin;
  budget.window_end = end;
  // The head starts where the probe reader does; the tail is addressed from
  // the end, as HTTP recording probes accept.
  if (begin || budget.cursor) {
    const auto moved =
        begin ? callbacks.seek(callbacks.context, -int64_t(end - begin), KIRINO_SEEK_END)
              : callbacks.seek(callbacks.context, 0, KIRINO_SEEK_SET);
    if (moved.status != KIRINO_OK || moved.actual_offset != int64_t(begin)) {
      out.status = moved.status == KIRINO_OK ? KIRINO_IO_ERROR : moved.status;
      return out;
    }
  }
  const auto remaining = [&] {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return uint32_t(std::clamp<int64_t>(left, 0, UINT32_MAX));
  };
  KirinoInputConfig ic{};
  ic.identity = kirino_analysis_identity(demux.mmt->analysis());
  ic.wait_for_mmt_context = true;
  ic.max_probe_bytes = ic.max_retained_bytes =
      size_t(std::min<uint64_t>(end - begin, kirino::input_probe_mmt_context_bytes));
  ic.max_probe_reads = UINT64_MAX;
  ic.max_probe_milliseconds = remaining();
  if (!ic.max_probe_milliseconds) {
    out.status = KIRINO_LIMIT;
    return out;
  }
  KirinoInput *raw_input = nullptr;
  out.status = kirino_input_create(&callbacks, &ic, &raw_input);
  if (out.status != KIRINO_OK)
    return out;
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(raw_input,
                                                                      kirino_input_release);
  out.status = kirino_input_probe(raw_input);
  if (out.status != KIRINO_OK)
    return out;
  KirinoDemuxConfig config{};
  config.input = raw_input;
  config.selection = demux.config.selection;
  config.max_prepare_bytes = end - begin;
  config.max_prepare_milliseconds = remaining();
  if (timeline) {
    config.has_mmt_timeline_origin = true;
    config.mmt_timeline_origin_us = *timeline;
  }
  KirinoDemux *raw = nullptr;
  out.status = kirino_demux_open(&callbacks, &config, &raw);
  if (out.status != KIRINO_OK)
    return out;
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> probe(raw, kirino_demux_destroy);
  KirinoCatalog *catalog = nullptr;
  out.status = kirino_demux_catalog(raw, &catalog);
  if (out.status != KIRINO_OK)
    return out;
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> owner(catalog,
                                                                          kirino_catalog_release);
  const auto &view = *kirino_catalog_view(catalog);
  std::vector<uint64_t> media, seen;
  for (size_t n = 0; n < view.track_count; ++n)
    if (view.tracks[n].kind == KIRINO_MEDIA_AUDIO || view.tracks[n].kind == KIRINO_MEDIA_VIDEO)
      media.push_back(view.tracks[n].id.value);
  const bool head = !timeline;
  for (;;) {
    KirinoPacket *next = nullptr;
    out.status = kirino_demux_next(raw, &next);
    if (out.status != KIRINO_OK)
      break;
    std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)> packet(next,
                                                                           kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    if (!p.pts.valid || p.pts.timescale <= 0 ||
        std::find(media.begin(), media.end(), p.track.value) == media.end())
      continue;
    out.observation = p.observation;
    int64_t at = 0, length = 0;
    if (!kirino::time::rescale_to_microseconds(p.pts.value, {1, uint32_t(p.pts.timescale)}, at))
      continue;
    if (p.duration.valid && p.duration.timescale > 0 &&
        !kirino::time::rescale_to_microseconds(p.duration.value,
                                               {1, uint32_t(p.duration.timescale)}, length))
      length = 0;
    if (head) {
      if (std::find(seen.begin(), seen.end(), p.track.value) != seen.end())
        continue;
      seen.push_back(p.track.value);
      out.first = std::min(out.first.value_or(at), at);
      if (seen.size() == media.size())
        break;
    } else if (length >= 0 && at <= INT64_MAX - length)
      out.last = std::max(out.last.value_or(at + length), at + length);
  }
  int64_t origin = 0;
  if (kirino_demux_mmt_timeline_origin(raw, &origin) == KIRINO_OK)
    out.timeline = origin;
  return out;
}

KirinoStatus probe_mmt_time(KirinoDemux &demux, const KirinoSource &source,
                            const KirinoRecordingProbeConfig &c, KirinoRecordingTimeInfo &out) {
  const auto started = Clock::now();
  out.source = kirino_analysis_identity(demux.mmt->analysis())->id;
  out.reason = KIRINO_TIME_UNVERIFIED_INPUT;
  out.probe_status = KIRINO_UNSUPPORTED;
  if (!c.source_consistency_checked)
    return KIRINO_UNSUPPORTED;
  const auto info = source.info(source.context);
  if (!info.finite || !info.seekable || !info.length_known || !info.length ||
      info.length > uint64_t(INT64_MAX)) {
    out.reason = KIRINO_TIME_RANGE_UNAVAILABLE;
    return KIRINO_UNSUPPORTED;
  }
  const auto bytes = std::min<uint64_t>(c.max_bytes ? c.max_bytes : KIRINO_RECORDING_PROBE_BYTES,
                                        KIRINO_RECORDING_PROBE_BYTES);
  // MMT input classification reads 4 KiB at a time, so the read bound
  // follows the byte bound instead of the TS policy's count.
  const auto reads = bytes / 4096 + KIRINO_RECORDING_PROBE_READS;
  const auto ms = std::min(c.max_milliseconds ? c.max_milliseconds
                                              : uint32_t(KIRINO_RECORDING_PROBE_MILLISECONDS),
                           uint32_t(KIRINO_RECORDING_PROBE_MILLISECONDS));
  const auto deadline = started + std::chrono::milliseconds(ms);
  ProbeSource budget(source, bytes, reads, ms);
  const auto callbacks = budget.source();
  KirinoStatus status = KIRINO_OK;
  const auto head = read_mmt_endpoint(
      budget, callbacks, demux, 0, std::min<uint64_t>(info.length, KIRINO_RECORDING_ENDPOINT_BYTES),
      std::nullopt, deadline);
  out.head_observation = head.observation;
  out.origin_observed = head.first.has_value();
  if (head.status != KIRINO_OK && head.status != KIRINO_END)
    status = head.status;
  std::optional<int64_t> last;
  if (head.first && head.timeline) {
    for (uint64_t window = 8u << 20;; window *= 2) {
      const auto size = std::min<uint64_t>(window, info.length);
      const auto tail = read_mmt_endpoint(budget, callbacks, demux, info.length - size, info.length,
                                          head.timeline, deadline);
      out.tail_observation = tail.observation;
      last = tail.last;
      status = tail.status == KIRINO_END ? KIRINO_END : tail.status;
      if (last || size == info.length || window >= KIRINO_RECORDING_ENDPOINT_BYTES ||
          status == KIRINO_SOURCE_CHANGED || status == KIRINO_CANCELLED)
        break;
    }
  }
  if (head.first && last) {
    if (const auto duration = span_between(*head.first, *last)) {
      out.observed_start = micros(*head.first);
      out.observed_end = micros(*last);
      out.duration = *duration;
      out.confidence = KIRINO_DURATION_ESTIMATED;
      out.basis = KIRINO_TIME_BOUNDED_ENDPOINTS;
      out.reason = KIRINO_TIME_INCOMPLETE;
      out.observed_end_offset = info.length;
      status = KIRINO_END;
    }
  }
  if (out.confidence == KIRINO_DURATION_UNKNOWN)
    out.reason =
        status == KIRINO_OK || status == KIRINO_END || (status == KIRINO_LIMIT && !head.first)
            ? KIRINO_TIME_NO_TIMESTAMPS
            : failure_reason(status);
  out.read_bytes = budget.reader.byte_count();
  out.read_count = budget.reader.read_count();
  out.elapsed_milliseconds = uint32_t(std::min<int64_t>(
      UINT32_MAX,
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()));
  if (status == KIRINO_LIMIT && out.elapsed_milliseconds >= ms)
    out.reason = KIRINO_TIME_DEADLINE;
  out.probe_status = status;
  return status == KIRINO_END ? KIRINO_OK : status;
}
} // namespace

extern "C" KirinoStatus kirino_demux_probe_time_info(KirinoDemux *demux, const KirinoSource *source,
                                                     const KirinoRecordingProbeConfig *requested) {
  if (!demux || !source)
    return KIRINO_INVALID_DATA;
  if (demux->mmt)
    return kirino::api::boundary([&] {
      KirinoRecordingTimeInfo result{};
      const auto status = probe_mmt_time(
          *demux, *source, requested ? *requested : KirinoRecordingProbeConfig{}, result);
      demux->probed_time = result;
      return status;
    });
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
