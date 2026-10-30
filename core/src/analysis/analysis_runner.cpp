// SPDX-License-Identifier: MPL-2.0
#include "analysis_internal.hpp"
#include "broadcast/resource_access.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <array>
#include <climits>
using namespace kirino::analysis;
template <class T, auto Release> using RunOwned = std::unique_ptr<T, decltype(Release)>;

struct KirinoAnalysisResult {
  std::unique_ptr<Reservation> reservation;
  std::atomic<size_t> refs{1};
  KirinoAnalysisResultView view{};
  std::shared_ptr<kirino::broadcast::BroadcastBudget> broadcast_budget;
  RunOwned<KirinoRecordingOrigin, kirino_recording_origin_release> origin{
      nullptr, kirino_recording_origin_release};
  RunOwned<KirinoSISnapshot, kirino_si_snapshot_release> si{nullptr, kirino_si_snapshot_release};
  RunOwned<KirinoClockSnapshot, kirino_clock_snapshot_release> clock{nullptr,
                                                                     kirino_clock_snapshot_release};
  RunOwned<KirinoMediaCatalog, kirino_media_catalog_release> media{nullptr,
                                                                   kirino_media_catalog_release};
  RunOwned<KirinoBroadcastSnapshot, kirino_broadcast_snapshot_release> broadcast{
      nullptr, kirino_broadcast_snapshot_release};
  RunOwned<KirinoBroadcastDelta, kirino_broadcast_delta_release> broadcast_changes{
      nullptr, kirino_broadcast_delta_release};
  RunOwned<KirinoRawPage, kirino_raw_page_release> raw{nullptr, kirino_raw_page_release};
  std::vector<RunOwned<KirinoModuleBundle, kirino_module_bundle_release>> modules;
  std::vector<KirinoAnalysisModuleView> module_views;
  RunOwned<KirinoBroadcastEventPage, kirino_broadcast_event_page_release> data_events{
      nullptr, kirino_broadcast_event_page_release};
  RunOwned<KirinoBroadcastBaseline, kirino_broadcast_baseline_release> broadcast_baseline{
      nullptr, kirino_broadcast_baseline_release};
};

struct KirinoAnalysisRun {
  std::unique_ptr<Reservation> workspace;
  KirinoAnalysisRequest request{};
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  kirino::InputReader reader;
  std::atomic<bool> closed{false};
  RunOwned<KirinoInput, kirino_input_release> input{nullptr, kirino_input_release};
  RunOwned<KirinoAnalysis, kirino_analysis_destroy> analysis{nullptr, kirino_analysis_destroy};
  RunOwned<KirinoBroadcast, kirino_broadcast_release> broadcast{nullptr, kirino_broadcast_release};
  RunOwned<KirinoRawPage, kirino_raw_page_release> raw{nullptr, kirino_raw_page_release};
  std::vector<uint16_t> services, raw_pids;
  std::vector<uint8_t> components;
  std::vector<KirinoModuleSelector> selectors;
  std::vector<std::optional<KirinoModuleKey>> module_keys;
  std::vector<RunOwned<KirinoModuleBundle, kirino_module_bundle_release>> modules;
  std::vector<KirinoBroadcastAccessState> module_states;
  bool resources_stale = false, resources_satisfied = false, resources_unsupported = false;
  uint64_t raw_sequence = UINT64_MAX, raw_loss = UINT64_MAX;
  bool raw_satisfied = false, broadcast_limited = false;
  MediaInspector media;
  KirinoAnalysisRunState state{};
  std::unique_ptr<KirinoAnalysisResult> terminal_envelope;
  RunOwned<KirinoAnalysisResult, kirino_analysis_result_release> cache{
      nullptr, kirino_analysis_result_release};
  uint64_t cache_content = UINT64_MAX, cache_state = 0, cache_clock = 0, cache_media = 0,
           cache_broadcast_content = 0, cache_broadcast_state = 0, cache_raw_sequence = 0,
           cache_raw_loss = 0, cache_event_sequence = 0, cache_event_loss = 0;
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
  void pump_broadcast();
  void pump_modules();
  void finish(KirinoAnalysisRunEnd, KirinoStatus);
  void outcome(KirinoStatus);
  void settle();

  bool past_deadline() const {
    return ((request.information & KIRINO_INFO_RAW_SI) && request.raw_request.deadline_uptime_ns &&
            kirino_broadcast_uptime_ns() >= request.raw_request.deadline_uptime_ns) ||
           std::chrono::steady_clock::now() - started >=
               std::chrono::milliseconds(request.max_milliseconds);
  }

  KirinoStatus step();
  KirinoAnalysisRunState query() const;
  KirinoAnalysisResult *result();
};

namespace {
constexpr uint32_t all_information = KIRINO_INFO_ALL;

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
  const bool wants_broadcast =
      request.information & (KIRINO_INFO_APPLICATIONS | KIRINO_INFO_RAW_SI | KIRINO_INFO_RESOURCES |
                             KIRINO_INFO_DATA_EVENTS);
  const size_t analysis_limit =
      wants_broadcast ? request.max_retained_bytes / 2 : request.max_retained_bytes;
  auto copy_filter = [](auto pointer, size_t count, auto &out, size_t maximum) {
    if ((!pointer && count) || count > maximum)
      throw kirino::api::Error{KIRINO_INVALID_DATA};
    if (count)
      out.assign(pointer, pointer + count);
  };
  if (request.information & KIRINO_INFO_RESOURCES) {
    if (!request.module_count)
      throw kirino::api::Error{KIRINO_INVALID_DATA};
    copy_filter(request.modules, request.module_count, selectors, 256);
    for (size_t i = 0; i < selectors.size(); ++i) {
      for (size_t j = 0; j < i; ++j)
        if (std::tie(selectors[i].service_id, selectors[i].component_tag, selectors[i].module_id) ==
            std::tie(selectors[j].service_id, selectors[j].component_tag, selectors[j].module_id))
          throw kirino::api::Error{KIRINO_INVALID_DATA};
      modules.emplace_back(nullptr, kirino_module_bundle_release);
    }
    module_keys.resize(selectors.size());
    module_states.resize(selectors.size(), KIRINO_BROADCAST_ACCESS_PENDING);
    request.modules = selectors.data();
  } else if (request.module_count)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  if (wants_broadcast) {
    copy_filter(request.broadcast.services, request.broadcast.service_count, services, 16);
    copy_filter(request.broadcast.component_tags, request.broadcast.component_count, components,
                64);
    copy_filter(request.broadcast.raw_pids, request.broadcast.raw_pid_count, raw_pids, 64);
    if (services.empty() && request.service_id)
      services.push_back(request.service_id);
    request.broadcast.services = services.data();
    request.broadcast.service_count = services.size();
    request.broadcast.component_tags = components.data();
    request.broadcast.component_count = components.size();
    request.broadcast.raw_pids = raw_pids.data();
    request.broadcast.raw_pid_count = raw_pids.size();
    request.broadcast.mask =
        ((request.information & KIRINO_INFO_APPLICATIONS) ? KIRINO_BROADCAST_CATALOG : 0) |
        ((request.information & KIRINO_INFO_RAW_SI) ? KIRINO_BROADCAST_RAW : 0) |
        ((request.information & KIRINO_INFO_RESOURCES) ? KIRINO_BROADCAST_RESOURCES : 0) |
        ((request.information & KIRINO_INFO_DATA_EVENTS) ? KIRINO_BROADCAST_EVENTS : 0);
    if (!request.raw_request.max_sections)
      request.raw_request.max_sections = 64;
    if (!request.raw_request.max_bytes)
      request.raw_request.max_bytes = 256 * 1024;
    const auto max_rows = request.broadcast_limits.max_raw_page_sections
                              ? request.broadcast_limits.max_raw_page_sections
                              : 64;
    if (request.raw_request.max_sections > max_rows || request.raw_request.has_cursor)
      throw kirino::api::Error{KIRINO_INVALID_DATA};
  }
  const size_t filter_bytes =
      services.capacity() * sizeof(uint16_t) + raw_pids.capacity() * sizeof(uint16_t) +
      components.capacity() + selectors.capacity() * sizeof(KirinoModuleSelector) +
      module_keys.capacity() * sizeof(module_keys[0]) + modules.capacity() * sizeof(modules[0]) +
      module_states.capacity() * sizeof(module_states[0]);
  const auto prefix = std::min<size_t>(256 * 1024, analysis_limit / 8);
  const size_t fixed =
      sizeof(*this) + filter_bytes + 4096 + prefix + sizeof(KirinoAnalysisResult) + 128;
  if (analysis_limit <= fixed + 1024)
    throw Limit{};
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  auto milliseconds =
      request.max_milliseconds - uint32_t(std::min<int64_t>(elapsed, request.max_milliseconds));
  if ((request.information & KIRINO_INFO_RAW_SI) && request.raw_request.deadline_uptime_ns) {
    auto now = kirino_broadcast_uptime_ns();
    auto remaining = request.raw_request.deadline_uptime_ns > now
                         ? request.raw_request.deadline_uptime_ns - now
                         : 0;
    milliseconds = uint32_t(
        std::min<uint64_t>(milliseconds, remaining / 1000000 + (remaining % 1000000 != 0)));
  }
  reader.begin(request.max_input_bytes, request.max_reads, milliseconds);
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
  ac.max_bytes = std::min<size_t>(1024 * 1024, analysis_limit - fixed);
  ac.max_parsed_bytes = std::min<size_t>(4 * 1024 * 1024, analysis_limit - fixed);
  ac.max_snapshot_bytes = analysis_limit;
  ac.max_snapshots = request.max_snapshots;
  KirinoAnalysis *a = nullptr;
  status = kirino_analysis_create(&ac, &a);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  analysis.reset(a);
  workspace = std::make_unique<Reservation>(
      a->budget(), Usage{0, 0, sizeof(*this) + filter_bytes + 4096 + prefix + 64, 0});
  terminal_envelope = std::make_unique<KirinoAnalysisResult>();
  terminal_envelope->reservation =
      std::make_unique<Reservation>(a->budget(), Usage{0, 0, sizeof(KirinoAnalysisResult) + 64, 1});
  if (wants_broadcast) {
    auto limits = request.broadcast_limits;
    const auto cap = request.max_retained_bytes - analysis_limit;
    limits.max_retained_bytes =
        limits.max_retained_bytes ? std::min(limits.max_retained_bytes, cap) : cap;
    KirinoBroadcast *b = nullptr;
    status = kirino_broadcast_create(&limits, &b);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    broadcast.reset(b);
    terminal_envelope->broadcast_budget = b->budget;
    status = kirino_analysis_set_broadcast(a, b, &request.broadcast);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    if (request.information & KIRINO_INFO_RAW_SI) {
      KirinoRawPage *page = nullptr;
      status = kirino_broadcast_raw(b, &request.raw_request, &page);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      raw.reset(page);
    }
    pump_broadcast();
  }
  state.requested = request.information;
  state.source = reader.info();
  update();
  media = inspector;
}

KirinoAnalysisRunState KirinoAnalysisRun::query() const {
  auto out = state;
  out.source_bytes = reader.byte_count();
  out.source_reads = reader.read_count();
  out.retained_bytes = analysis->budget()->usage().storage;
  if (broadcast) {
    KirinoBroadcastSummary summary{};
    kirino_broadcast_query(broadcast.get(), &summary);
    out.retained_bytes += summary.retained_bytes;
  }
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

void KirinoAnalysisRun::pump_broadcast() {
  if (!broadcast)
    return;
  // Each batch shares the runner deadline and cancellation budget.
  do {
    if (past_deadline() || reader.interrupted())
      return;
    auto status = kirino_broadcast_process(broadcast.get(), selectors.empty() ? 0 : 1);
    if (status != KIRINO_OK) {
      if (status == KIRINO_LIMIT) {
        broadcast_limited = true;
        return;
      }
      throw kirino::api::Error{status};
    }
    pump_modules();
    std::lock_guard lock(broadcast->ingress_mutex);
    if (broadcast->ingress.empty())
      return;
  } while (true);
}

void KirinoAnalysisRun::pump_modules() {
  if (selectors.empty())
    return;
  resources_satisfied = true;
  resources_unsupported = false;
  for (size_t i = 0; i < selectors.size(); ++i) {
    if (reader.interrupted() || past_deadline()) {
      resources_satisfied = false;
      return;
    }
    KirinoModuleKey key{};
    auto status = kirino_broadcast_module_key(broadcast.get(), &selectors[i], &key);
    if (status != KIRINO_OK && status != KIRINO_AGAIN)
      throw kirino::api::Error{status};
    if (module_keys[i]) {
      if (status != KIRINO_OK || kirino::broadcast::internal_key(key) !=
                                     kirino::broadcast::internal_key(*module_keys[i])) {
        resources_stale = true;
        module_states[i] = KIRINO_BROADCAST_ACCESS_STALE;
      }
    } else if (status == KIRINO_OK)
      module_keys[i] = key;
    if (module_keys[i] && !modules[i] && !resources_stale) {
      KirinoModuleResult result{};
      status = kirino_broadcast_acquire_module(broadcast.get(), &*module_keys[i], &result);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      module_states[i] = result.state;
      modules[i].reset(result.bundle);
      if (result.state == KIRINO_BROADCAST_ACCESS_LIMITED)
        broadcast_limited = true;
      if (result.state == KIRINO_BROADCAST_ACCESS_STALE)
        resources_stale = true;
    }
    resources_unsupported |= module_states[i] == KIRINO_BROADCAST_ACCESS_UNSUPPORTED;
    resources_satisfied &= bool(modules[i]);
  }
  resources_satisfied &= !resources_stale;
}

void KirinoAnalysisRun::update() {
  kirino_input_info(input.get(), &state.format);
  kirino_analysis_query(analysis.get(), &state.acquisition);
  if (media.context)
    media.query(media.context, &state);
  if (broadcast) {
    kirino_broadcast_query(broadcast.get(), &state.broadcast);
    if ((state.broadcast.raw.reasons | state.broadcast.catalog.reasons |
         state.broadcast.events.reasons) &
        KIRINO_ACQUISITION_REASON_LIMIT)
      broadcast_limited = true;
    if ((request.information & KIRINO_INFO_RAW_SI) && !raw_satisfied && !past_deadline() &&
        (!raw || raw_sequence != state.broadcast.raw_sequence ||
         raw_loss != state.broadcast.raw_diagnostic_revision)) {
      KirinoRawPage *page = nullptr;
      auto status = kirino_broadcast_raw(broadcast.get(), &request.raw_request, &page);
      if (status == KIRINO_LIMIT)
        broadcast_limited = true;
      else if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      else {
        raw.reset(page);
        raw_sequence = state.broadcast.raw_sequence;
        raw_loss = state.broadcast.raw_diagnostic_revision;
        auto view = kirino_raw_page_view(page);
        state.raw_end = view->end;
        raw_satisfied = view->section_count >= request.raw_request.max_sections;
        if (view->end == KIRINO_RAW_BYTE_LIMIT)
          broadcast_limited = true;
      }
    }
  }
  if (raw)
    state.raw_end = kirino_raw_page_view(raw.get())->end;
  uint32_t satisfied = state.format.state == KIRINO_INPUT_IDENTIFIED ? KIRINO_INFO_INPUT : 0;
  const std::array<std::pair<uint32_t, KirinoAcquisitionItem>, 11> items{
      {{KIRINO_INFO_PAT, state.acquisition.inventory},
       {KIRINO_INFO_PMT, state.acquisition.components},
       {KIRINO_INFO_SERVICES, state.acquisition.services},
       {KIRINO_INFO_EVENTS, state.acquisition.events},
       {KIRINO_INFO_BROADCAST_TIME, state.acquisition.clock},
       {KIRINO_INFO_CLOCK_MAPPING, state.acquisition.clock_mapping},
       {KIRINO_INFO_TRACKS, state.tracks},
       {KIRINO_INFO_CODEC_HEADERS, state.codec_headers},
       {KIRINO_INFO_DURATION, state.duration},
       {KIRINO_INFO_APPLICATIONS, state.broadcast.catalog},
       {KIRINO_INFO_DATA_EVENTS, state.broadcast.events}}};
  state.unsupported = 0;
  for (auto [bit, item] : items) {
    if (ready(item))
      satisfied |= bit;
    if (item.state == KIRINO_ACQUISITION_UNSUPPORTED)
      state.unsupported |= bit;
  }
  if (raw_satisfied)
    satisfied |= KIRINO_INFO_RAW_SI;
  if (resources_satisfied)
    satisfied |= KIRINO_INFO_RESOURCES;
  if (resources_unsupported)
    state.unsupported |= KIRINO_INFO_RESOURCES;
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
    pump_broadcast();
    update();
    settle();
    if (state.end != KIRINO_RUN_ACTIVE)
      return KIRINO_OK;
    if (resources_stale) {
      finish(KIRINO_RUN_STALE, KIRINO_OK);
      return KIRINO_OK;
    }
    if (broadcast_limited) {
      finish(KIRINO_RUN_RETAIN_LIMIT, KIRINO_LIMIT);
      return KIRINO_OK;
    }
    if (status == KIRINO_END) {
      kirino_analysis_finish(analysis.get());
      pump_broadcast();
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
           {state.acquisition.inventory, state.acquisition.components, state.acquisition.services,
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
      cache_end == state.end && cache_broadcast_content == state.broadcast.stamp.content_revision &&
      cache_broadcast_state == state.broadcast.stamp.state_revision &&
      cache_raw_sequence == raw_sequence && cache_raw_loss == raw_loss &&
      cache_event_sequence == state.broadcast.event_sequence &&
      cache_event_loss == state.broadcast.event_loss_revision) {
    kirino_analysis_result_retain(cache.get());
    return cache.get();
  }
  cache.reset();
  auto result = std::make_unique<KirinoAnalysisResult>();
  result->broadcast_budget = broadcast ? broadcast->budget : nullptr;
  try {
    result->reservation = std::make_unique<Reservation>(
        analysis->budget(),
        Usage{0, 0,
              sizeof(KirinoAnalysisResult) + 64 +
                  selectors.size() * (sizeof(KirinoAnalysisModuleView) + sizeof(modules[0])),
              1});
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
      KirinoRecordingOrigin *origin = nullptr;
      status = kirino_analysis_recording_origin(analysis.get(), &origin);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->origin.reset(origin);
      result->view.recording_origin = origin;
    }
    if (broadcast &&
        (request.broadcast.mask & (KIRINO_BROADCAST_RESOURCES | KIRINO_BROADCAST_EVENTS))) {
      KirinoBroadcastDelta *changes = nullptr;
      status = kirino_broadcast_changes(broadcast.get(), nullptr, &changes);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->broadcast_changes.reset(changes);
      result->view.broadcast_changes = changes;
    }
    if (broadcast && (request.information & KIRINO_INFO_APPLICATIONS)) {
      KirinoBroadcastSnapshot *b = nullptr;
      if (result->broadcast_changes) {
        b = const_cast<KirinoBroadcastSnapshot *>(
            kirino_broadcast_delta_catalog(result->broadcast_changes.get()));
        kirino_broadcast_snapshot_retain(b);
        status = KIRINO_OK;
      } else {
        status = kirino_broadcast_snapshot(broadcast.get(), 0, &b);
      }
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->broadcast.reset(b);
      result->view.broadcast = b;
    }
    result->modules.reserve(modules.size());
    result->module_views.reserve(modules.size());
    for (size_t i = 0; i < modules.size(); ++i) {
      kirino_module_bundle_retain(modules[i].get());
      result->modules.emplace_back(modules[i].get(), kirino_module_bundle_release);
      result->module_views.push_back({selectors[i], module_keys[i].has_value(),
                                      module_keys[i].value_or(KirinoModuleKey{}), module_states[i],
                                      modules[i].get()});
    }
    result->view.modules = result->module_views.data();
    result->view.module_count = result->module_views.size();
    if (request.information & KIRINO_INFO_DATA_EVENTS) {
      KirinoBroadcastEventPage *events = nullptr;
      status = kirino_broadcast_events(broadcast.get(), nullptr, 2048, &events);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->data_events.reset(events);
      result->view.data_events = events;
      KirinoBroadcastBaseline *baseline = nullptr;
      status = kirino_broadcast_resynchronize(broadcast.get(), &baseline);
      if (status != KIRINO_OK)
        throw kirino::api::Error{status};
      result->broadcast_baseline.reset(baseline);
      result->view.broadcast_baseline = baseline;
    }
    if (raw) {
      kirino_raw_page_retain(raw.get());
      result->raw.reset(raw.get());
      result->view.raw = raw.get();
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
  cache_broadcast_content = state.broadcast.stamp.content_revision;
  cache_broadcast_state = state.broadcast.stamp.state_revision;
  cache_raw_sequence = raw_sequence;
  cache_raw_loss = raw_loss;
  cache_event_sequence = state.broadcast.event_sequence;
  cache_event_loss = state.broadcast.event_loss_revision;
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

extern "C" KirinoStatus
kirino_analysis_result_reserve_broadcast_copied_bytes(const KirinoAnalysisResult *r, size_t bytes,
                                                      KirinoInformationBytes **out) {
  return kirino::broadcast::reserve_copy(r ? r->broadcast_budget : nullptr, bytes, out);
}
