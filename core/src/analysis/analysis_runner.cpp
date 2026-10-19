// SPDX-License-Identifier: MPL-2.0
#include "analysis_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <array>
#include <climits>
using namespace kirino::analysis;
template <class T, auto Release> using RunOwned = std::unique_ptr<T, decltype(Release)>;

struct KirinoAnalysisResult {
  std::atomic<size_t> refs{1};
  KirinoAnalysisResultView view{};
  RunOwned<KirinoSISnapshot, kirino_si_snapshot_release> si{nullptr, kirino_si_snapshot_release};
  RunOwned<KirinoClockSnapshot, kirino_clock_snapshot_release> clock{nullptr,
                                                                     kirino_clock_snapshot_release};
  RunOwned<KirinoMediaCatalog, kirino_media_catalog_release> media{nullptr,
                                                                   kirino_media_catalog_release};
  std::unique_ptr<Reservation> reservation;
};

struct KirinoAnalysisRun {
  KirinoAnalysisRequest request{};
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  kirino::InputReader reader;
  std::atomic<bool> closed{false};
  RunOwned<KirinoInput, kirino_input_release> input{nullptr, kirino_input_release};
  RunOwned<KirinoAnalysis, kirino_analysis_destroy> analysis{nullptr, kirino_analysis_destroy};
  std::unique_ptr<Reservation> workspace;
  MediaInspector media;
  KirinoAnalysisRunState state{};
  std::unique_ptr<KirinoAnalysisResult> terminal_envelope;
  RunOwned<KirinoAnalysisResult, kirino_analysis_result_release> cache{
      nullptr, kirino_analysis_result_release};
  uint64_t cache_content = UINT64_MAX, cache_state = 0, cache_clock = 0, cache_media = 0;
  KirinoAnalysisRunEnd cache_end = KIRINO_RUN_ACTIVE;
  bool classified = false;
  explicit KirinoAnalysisRun(const KirinoSource &, KirinoAnalysisRequest, MediaInspector);

  ~KirinoAnalysisRun() {
    reader.end();
    if (media.context)
      media.destroy(media.context);
  }

  KirinoSource callbacks();
  void update();
  void finish(KirinoAnalysisRunEnd, KirinoStatus);
  void outcome(KirinoStatus);
  void settle();

  bool past_deadline() const {
    return std::chrono::steady_clock::now() - started >=
           std::chrono::milliseconds(request.max_milliseconds);
  }

  KirinoStatus step();
  KirinoAnalysisRunState query() const;
  KirinoAnalysisResult *result();
};

namespace {
constexpr uint32_t all_information = 1023;

bool ready(KirinoAcquisitionItem i) {
  return i.state == KIRINO_ACQUISITION_AVAILABLE || i.state == KIRINO_ACQUISITION_ABSENT;
}

KirinoAnalysisRunEnd end_for(KirinoStatus s, kirino::ReadLimit limit) {
  switch (s) {
  case KIRINO_END:
    return KIRINO_RUN_EOF;
  case KIRINO_CANCELLED:
    return KIRINO_RUN_CANCELLED;
  case KIRINO_LIMIT:
    switch (limit) {
    case kirino::ReadLimit::bytes:
      return KIRINO_RUN_BYTE_LIMIT;
    case kirino::ReadLimit::reads:
      return KIRINO_RUN_READ_LIMIT;
    case kirino::ReadLimit::deadline:
      return KIRINO_RUN_DEADLINE;
    default:
      return KIRINO_RUN_RETAIN_LIMIT;
    }
  case KIRINO_UNSUPPORTED:
    return KIRINO_RUN_UNSUPPORTED;
  case KIRINO_INVALID_DATA:
    return KIRINO_RUN_INVALID_INPUT;
  case KIRINO_NO_MEMORY:
    return KIRINO_RUN_NO_MEMORY;
  case KIRINO_SOURCE_CHANGED:
    return KIRINO_RUN_SOURCE_CHANGED;
  default:
    return KIRINO_RUN_IO_FAILURE;
  }
}
} // namespace

KirinoSource KirinoAnalysisRun::callbacks() {
  return {this,
          [](void *p) {
            auto info = static_cast<KirinoAnalysisRun *>(p)->reader.info();
            info.seekable = false;
            return info;
          },
          [](void *p, uint8_t *b, size_t n) {
            return static_cast<KirinoAnalysisRun *>(p)->reader.read(b, n);
          },
          nullptr,
          [](void *p) { static_cast<KirinoAnalysisRun *>(p)->reader.cancel(); },
          [](void *) {},
          [](void *) {}};
}

KirinoAnalysisRun::KirinoAnalysisRun(const KirinoSource &source, KirinoAnalysisRequest r,
                                     MediaInspector inspector)
    : request(r), reader(source) {
  if (!request.max_input_bytes)
    request.max_input_bytes = 64 * 1024 * 1024;
  if (!request.max_reads)
    request.max_reads = 65536;
  if (!request.max_milliseconds)
    request.max_milliseconds = 5000;
  if (!request.max_retained_bytes)
    request.max_retained_bytes = 16 * 1024 * 1024;
  if (!request.max_snapshots)
    request.max_snapshots = 32;
  const auto prefix = std::min<size_t>(256 * 1024, request.max_retained_bytes / 8);
  const size_t fixed = sizeof(*this) + 4096 + prefix + sizeof(KirinoAnalysisResult) + 128;
  if (request.max_retained_bytes <= fixed + 1024)
    throw Limit{};
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  reader.begin(request.max_input_bytes, request.max_reads,
               request.max_milliseconds -
                   uint32_t(std::min<int64_t>(elapsed, request.max_milliseconds)));
  auto source_view = callbacks();
  KirinoInputConfig ic{};
  ic.max_probe_bytes = std::min<uint64_t>(prefix, request.max_input_bytes);
  ic.max_retained_bytes = prefix;
  ic.max_probe_reads = UINT64_MAX;
  ic.max_probe_milliseconds = UINT32_MAX;
  KirinoInput *i = nullptr;
  auto status = kirino_input_create(&source_view, &ic, &i);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  input.reset(i);
  KirinoAnalysisConfig ac{};
  ac.identity = i->identity;
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  ac.service_id = request.service_id;
  ac.observe_clock = (request.information & KIRINO_INFO_CLOCK_MAPPING) != 0;
  ac.max_input_bytes = request.max_input_bytes;
  ac.max_bytes = std::min<size_t>(1024 * 1024, request.max_retained_bytes - fixed);
  ac.max_parsed_bytes = std::min<size_t>(4 * 1024 * 1024, request.max_retained_bytes - fixed);
  ac.max_snapshot_bytes = request.max_retained_bytes;
  ac.max_snapshots = request.max_snapshots;
  KirinoAnalysis *a = nullptr;
  status = kirino_analysis_create(&ac, &a);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  analysis.reset(a);
  workspace =
      std::make_unique<Reservation>(a->budget, Usage{0, 0, sizeof(*this) + 4096 + prefix + 64, 0});
  terminal_envelope = std::make_unique<KirinoAnalysisResult>();
  terminal_envelope->reservation =
      std::make_unique<Reservation>(a->budget, Usage{0, 0, sizeof(KirinoAnalysisResult) + 64, 1});
  state.requested = request.information;
  state.source = reader.info();
  update();
  media = inspector;
}

KirinoAnalysisRunState KirinoAnalysisRun::query() const {
  auto out = state;
  out.source_bytes = reader.byte_count();
  out.source_reads = reader.read_count();
  out.retained_bytes = analysis->budget->usage().storage;
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  started)
                .count();
  out.elapsed_milliseconds = uint32_t(std::min<int64_t>(ms, UINT32_MAX));
  if (out.end == KIRINO_RUN_ACTIVE && reader.interrupted()) {
    out.status = reader.status();
    out.end = end_for(out.status, reader.limit_reason());
  } else if (out.end == KIRINO_RUN_ACTIVE && past_deadline()) {
    out.status = KIRINO_LIMIT;
    out.end = KIRINO_RUN_DEADLINE;
  }
  return out;
}

void KirinoAnalysisRun::finish(KirinoAnalysisRunEnd end, KirinoStatus status) {
  if (state.end != KIRINO_RUN_ACTIVE)
    return;
  if (end == KIRINO_RUN_SATISFIED && reader.interrupted()) {
    status = reader.status();
    end = end_for(status, reader.limit_reason());
  } else if (end == KIRINO_RUN_SATISFIED && past_deadline()) {
    status = KIRINO_LIMIT;
    end = KIRINO_RUN_DEADLINE;
  }
  state.end = end;
  state.status = status;
  closed = true;
  reader.end();
  kirino_analysis_finish(analysis.get());
  update();
}

void KirinoAnalysisRun::outcome(KirinoStatus status) {
  if (reader.interrupted())
    status = reader.status();
  else if (!classified && status == KIRINO_LIMIT) {
    auto end = state.format.end_reason;
    if (end == KIRINO_INPUT_END_BYTE_LIMIT || end == KIRINO_INPUT_END_READ_LIMIT ||
        end == KIRINO_INPUT_END_DEADLINE) {
      finish(end == KIRINO_INPUT_END_BYTE_LIMIT   ? KIRINO_RUN_BYTE_LIMIT
             : end == KIRINO_INPUT_END_READ_LIMIT ? KIRINO_RUN_READ_LIMIT
                                                  : KIRINO_RUN_DEADLINE,
             status);
      return;
    }
  }
  finish(end_for(status, reader.limit_reason()), status);
}

void KirinoAnalysisRun::settle() {
  if (state.end == KIRINO_RUN_ACTIVE && reader.interrupted())
    outcome(reader.status());
  else if (state.end == KIRINO_RUN_ACTIVE && past_deadline())
    finish(KIRINO_RUN_DEADLINE, KIRINO_LIMIT);
}

void KirinoAnalysisRun::update() {
  kirino_input_info(input.get(), &state.format);
  kirino_analysis_query(analysis.get(), &state.acquisition);
  if (media.context)
    media.query(media.context, &state);
  uint32_t satisfied = state.format.state == KIRINO_INPUT_IDENTIFIED ? KIRINO_INFO_INPUT : 0;
  const std::array<std::pair<uint32_t, KirinoAcquisitionItem>, 9> items{
      {{KIRINO_INFO_PAT, state.acquisition.pat},
       {KIRINO_INFO_PMT, state.acquisition.pmt},
       {KIRINO_INFO_SERVICES, state.acquisition.services},
       {KIRINO_INFO_EVENTS, state.acquisition.events},
       {KIRINO_INFO_BROADCAST_TIME, state.acquisition.clock},
       {KIRINO_INFO_CLOCK_MAPPING, state.acquisition.clock_mapping},
       {KIRINO_INFO_TRACKS, state.tracks},
       {KIRINO_INFO_CODEC_HEADERS, state.codec_headers},
       {KIRINO_INFO_DURATION, state.duration}}};
  state.unsupported = 0;
  for (auto [bit, item] : items) {
    if (ready(item))
      satisfied |= bit;
    if (item.state == KIRINO_ACQUISITION_UNSUPPORTED)
      state.unsupported |= bit;
  }
  state.satisfied = satisfied & state.requested;
  state.unsupported &= state.requested;
  if (state.format.state == KIRINO_INPUT_IDENTIFIED &&
      (state.format.outer == KIRINO_OUTER_TLV || state.format.inner != KIRINO_INNER_TS))
    state.unsupported = state.requested & ~uint32_t(KIRINO_INFO_INPUT);
}

KirinoStatus KirinoAnalysisRun::step() {
  settle();
  if (state.end != KIRINO_RUN_ACTIVE)
    return KIRINO_OK;
  try {
    if (!classified) {
      auto status = kirino_input_probe(input.get());
      update();
      if (status != KIRINO_OK) {
        outcome(status);
        return KIRINO_OK;
      }
      classified = true;
      if ((state.satisfied & request.information) == request.information) {
        finish(KIRINO_RUN_SATISFIED, KIRINO_OK);
        return KIRINO_OK;
      }
      if (state.format.inner != KIRINO_INNER_TS || state.format.outer == KIRINO_OUTER_TLV) {
        finish(KIRINO_RUN_UNSUPPORTED, KIRINO_UNSUPPORTED);
        return KIRINO_OK;
      }
    }
    KirinoStatus status;
    if (media.context)
      status = media.step(media.context, input.get(), analysis.get(), &request);
    else {
      std::array<uint8_t, 4096> bytes{};
      auto source = kirino_input_source(input.get());
      auto read = source.read(source.context, bytes.data(), bytes.size());
      status = read.status;
      if (status == KIRINO_OK)
        status =
            kirino_analysis_feed(analysis.get(), bytes.data(), read.count, read.physical_offset);
    }
    update();
    settle();
    if (state.end != KIRINO_RUN_ACTIVE)
      return KIRINO_OK;
    if (status == KIRINO_END) {
      kirino_analysis_finish(analysis.get());
      update();
      if ((state.satisfied & request.information) == request.information)
        finish(KIRINO_RUN_SATISFIED, KIRINO_OK);
      else if (((state.satisfied | state.unsupported) & request.information) == request.information)
        finish(KIRINO_RUN_UNSUPPORTED, KIRINO_UNSUPPORTED);
      else
        outcome(status);
      return KIRINO_OK;
    }
    if (status != KIRINO_OK && status != KIRINO_AGAIN) {
      outcome(status);
      return KIRINO_OK;
    }
    if ((state.satisfied & request.information) == request.information)
      finish(KIRINO_RUN_SATISFIED, KIRINO_OK);
    else if (((state.satisfied | state.unsupported) & request.information) == request.information)
      finish(KIRINO_RUN_UNSUPPORTED, KIRINO_UNSUPPORTED);
    else {
      for (auto item :
           {state.acquisition.pat, state.acquisition.pmt, state.acquisition.services,
            state.acquisition.events, state.acquisition.clock, state.acquisition.clock_mapping})
        if (item.reasons & KIRINO_ACQUISITION_REASON_LIMIT) {
          finish(KIRINO_RUN_RETAIN_LIMIT, KIRINO_LIMIT);
          break;
        }
    }
  } catch (const Limit &) {
    finish(KIRINO_RUN_RETAIN_LIMIT, KIRINO_LIMIT);
  } catch (const kirino::api::Error &e) {
    outcome(e.status);
  } catch (const std::bad_alloc &) {
    finish(KIRINO_RUN_NO_MEMORY, KIRINO_NO_MEMORY);
  }
  return KIRINO_OK;
}

KirinoAnalysisResult *KirinoAnalysisRun::result() {
  settle();
  update();
  auto current = query();
  auto media_revision = state.media_revision;
  if (cache && cache_content == state.acquisition.content_revision &&
      cache_state == state.acquisition.state_revision &&
      cache_clock == state.acquisition.clock_mapping_revision && cache_media == media_revision &&
      cache_end == state.end) {
    kirino_analysis_result_retain(cache.get());
    return cache.get();
  }
  cache.reset();
  auto result = std::make_unique<KirinoAnalysisResult>();
  try {
    result->reservation = std::make_unique<Reservation>(
        analysis->budget, Usage{0, 0, sizeof(KirinoAnalysisResult) + 64, 1});
    KirinoStatus status = KIRINO_OK;
    if (request.information & (KIRINO_INFO_PAT | KIRINO_INFO_PMT | KIRINO_INFO_SERVICES |
                               KIRINO_INFO_EVENTS | KIRINO_INFO_BROADCAST_TIME)) {
      KirinoSISnapshot *si = nullptr;
      status = kirino_analysis_snapshot(analysis.get(), 0, &si);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->si.reset(si);
      result->view.si = si;
    }
    if (request.information & KIRINO_INFO_CLOCK_MAPPING) {
      KirinoClockSnapshot *c = nullptr;
      status = kirino_analysis_clock_snapshot(analysis.get(), &c);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->clock.reset(c);
      result->view.clock = c;
    }
    if (media.context) {
      KirinoMediaCatalog *m = nullptr;
      status = media.snapshot(media.context, &m);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->media.reset(m);
      result->view.media = m;
    }
  } catch (const kirino::api::Error &e) {
    if (e.status != KIRINO_LIMIT)
      throw;
    result.reset();
    finish(KIRINO_RUN_RETAIN_LIMIT, KIRINO_LIMIT);
    result = std::move(terminal_envelope);
    current = query();
    result->view.omitted = request.information;
  }

  result->view.state = current;
  cache_content = state.acquisition.content_revision;
  cache_state = state.acquisition.state_revision;
  cache_clock = state.acquisition.clock_mapping_revision;
  cache_media = media_revision;
  cache_end = state.end;
  cache.reset(result.release());
  kirino_analysis_result_retain(cache.get());
  return cache.get();
}

KirinoStatus kirino::analysis::create_run(const KirinoSource *source,
                                          const KirinoAnalysisRequest *r, MediaInspector inspector,
                                          KirinoAnalysisRun **out) {
  if (out)
    *out = nullptr;
  if (!source || !r || !out || !source->info || !source->read || !source->cancel ||
      !source->retain || !source->release || !r->information || (r->information & ~all_information))
    return KIRINO_INVALID_DATA;
  if ((r->information & media_information) && !inspector.context)
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary([&] {
    *out = new KirinoAnalysisRun(*source, *r, inspector);
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_analysis_run_create(const KirinoSource *s,
                                                   const KirinoAnalysisRequest *r,
                                                   KirinoAnalysisRun **out) {
  return create_run(s, r, {}, out);
}

extern "C" KirinoStatus kirino_analysis_run_step(KirinoAnalysisRun *r) {
  if (!r)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] { return r->step(); });
}

extern "C" KirinoStatus kirino_analysis_run_query(const KirinoAnalysisRun *r,
                                                  KirinoAnalysisRunState *out) {
  if (!r || !out)
    return KIRINO_INVALID_DATA;
  *out = r->query();
  return KIRINO_OK;
}

extern "C" KirinoStatus kirino_analysis_run_result(KirinoAnalysisRun *r,
                                                   KirinoAnalysisResult **out) {
  if (out)
    *out = nullptr;
  if (!r || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = r->result();
    return KIRINO_OK;
  });
}

extern "C" void kirino_analysis_run_destroy(KirinoAnalysisRun *r) { delete r; }

extern "C" void kirino_analysis_run_cancel(KirinoAnalysisRun *r) {
  if (r && !r->closed.load())
    r->reader.cancel();
}

extern "C" const KirinoAnalysisResultView *
kirino_analysis_result_view(const KirinoAnalysisResult *r) {
  return r ? &r->view : nullptr;
}

extern "C" void kirino_analysis_result_retain(KirinoAnalysisResult *r) {
  if (r)
    ++r->refs;
}

extern "C" void kirino_analysis_result_release(KirinoAnalysisResult *r) {
  if (r && !--r->refs)
    delete r;
}

extern "C" KirinoStatus kirino_analysis_result_reserve_copied_bytes(const KirinoAnalysisResult *r,
                                                                    size_t bytes,
                                                                    KirinoInformationBytes **out) {
  return reserve_copied_bytes(r ? r->reservation->budget : nullptr, bytes, out);
}
