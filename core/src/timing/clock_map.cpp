// SPDX-License-Identifier: MPL-2.0
#include "clock_map.hpp"
#include "catalog/catalog_internal.hpp"
#include "dvr_clock.hpp"
#include "input/input_internal.hpp"
#include <algorithm>
#include <cstring>
using namespace kirino::timing;
using namespace kirino::analysis;

namespace kirino::timing {
bool checked_add(int64_t a, int64_t b, int64_t &out) noexcept {
  if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
    return false;
  out = a + b;
  return true;
}

bool checked_sub(int64_t a, int64_t b, int64_t &out) noexcept {
  if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b))
    return false;
  out = a - b;
  return true;
}

KirinoTime micros(int64_t n) noexcept { return {n, 1000000, 0, true}; }

KirinoClockPointView project_clock(const KirinoClockEvidence &e, const IntervalState *interval,
                                   std::optional<int64_t> at) {
  auto out = e.point;
  out.state = KIRINO_PROJECTION_UNKNOWN;
  out.reason = KIRINO_PROJECTION_NO_CLOCK;
  if (!interval || !interval->has_pcr)
    return out;
  const auto requested = at.value_or(e.point.stamp.time.value);
  int64_t t = 0;
  if (!checked_add(requested, e.clock_offset_us, t))
    return out;
  out.stamp.time = micros(requested);
  out.stamp.time.epoch = e.point.stamp.time.epoch;
  if (t < interval->view.value.ts.begin.value || t > interval->view.value.ts.end.value) {
    out.reason = KIRINO_PROJECTION_OUTSIDE_COVERAGE;
    return out;
  }
  if (!interval->has_utc) {
    out.reason = interval->anchor_evicted ? KIRINO_PROJECTION_EVICTED : KIRINO_PROJECTION_NO_UTC;
    if (interval->anchor_evicted)
      out.state = KIRINO_PROJECTION_STALE;
    return out;
  }
  if (interval->ambiguous) {
    out.state = KIRINO_PROJECTION_AMBIGUOUS;
    out.reason = KIRINO_PROJECTION_CONFLICT;
    return out;
  }
  int64_t low = 0, high = 0;
  if (!checked_add(t, interval->utc_lower_offset, low) ||
      !checked_add(t, interval->utc_upper_offset, high))
    return out;
  out.utc_lower = micros(low);
  out.utc_upper = micros(high);
  out.state = KIRINO_PROJECTION_KNOWN;
  out.reason = KIRINO_PROJECTION_NO_REASON;
  return out;
}

ClockJournal::ClockJournal(kirino::analysis::TSState &a) : analysis(a) {
  auto owner = std::make_shared<KirinoClockJournalIdentity>();
  owner->reservation = std::make_unique<Reservation>(a.budget, Usage{0, 0, sizeof(*owner) + 64, 0});
  journal = std::move(owner);
  reservation =
      std::make_unique<Reservation>(a.budget, Usage{0, sizeof(*this) + 64, sizeof(*this) + 64, 0});
}

void ClockJournal::invalidate_history() {
  if (analysis.summary.program_history_revision == UINT64_MAX)
    throw Limit{};
  ++analysis.summary.program_history_revision;
  history_cache.reset();
}

void ClockJournal::changed() {
  if (revision == UINT64_MAX)
    throw Limit{};
  ++revision;
  cache.reset();
  publication_cache.reset();
}

void ClockJournal::first_offset(uint64_t offset) {
  if (offset)
    analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_HEAD_MISSING);
  if (!origin_set) {
    origin_set = true;
    origin = offset == 0;
    changed();
  }
}

void ClockJournal::ensure_interval() {
  if (!intervals.empty()) {
    if (!intervals.back().state.has_pcr) {
      auto &v = intervals.back().state.view;
      v.service = service;
      v.value.ts.pcr_pid = pcr_pid;
      v.observation = analysis.summary.observation;
    }
    return;
  }
  if (serial == UINT64_MAX)
    throw Limit{};
  Interval entry;
  entry.reservation = std::make_unique<Reservation>(
      analysis.budget, Usage{0, sizeof(Interval) + 64, sizeof(Interval) + 64, 0});
  entry.state.view.id = ++serial;
  entry.state.view.observation = analysis.summary.observation;
  entry.state.view.service = service;
  entry.state.view.kind = KIRINO_TRANSPORT_TS;
  entry.state.view.value.ts.pcr_pid = pcr_pid;
  intervals.push_back(std::move(entry));
  changed();
}

bool ClockJournal::seed_dvr(const KirinoDVRClockBinding &binding) {
  if (analysis.input_bytes ||
      !kirino::time::valid_dvr_clock(binding, kirino_source_identity_id(analysis.identity),
                                     analysis.selected_sid))
    return false;
  if (analysis.dvr_recording_origin)
    recording_origin_changed();
  dvr_seed = binding;
  analysis.dvr_recording_origin.reset();
  selected_sid = binding.ts_service_id;
  seed_pcr_time();
  return true;
}

bool ClockJournal::matches_dvr(const KirinoDVRClockBinding &binding) const {
  if (!dvr_seed)
    return false;
  const auto &seed = *dvr_seed;
  return seed.coordinate_kind == binding.coordinate_kind && seed.dvr_id == binding.dvr_id &&
         seed.source.value == binding.source.value &&
         seed.service.source.value == binding.service.source.value &&
         seed.service.value == binding.service.value &&
         seed.timeline_epoch == binding.timeline_epoch &&
         seed.bootstrap_begin == binding.bootstrap_begin &&
         seed.bootstrap_end == binding.bootstrap_end && seed.pcr_offset == binding.pcr_offset &&
         seed.raw_pcr90k == binding.raw_pcr90k && seed.expanded_pcr90k == binding.expanded_pcr90k &&
         seed.target_pts90k == binding.target_pts90k &&
         seed.ts_service_id == binding.ts_service_id && seed.transport == binding.transport;
}

void ClockJournal::recording_origin_changed() {
  changed();
  analysis.summary.clock_mapping_revision = revision;
}

void ClockJournal::seed_pcr_time() {
  if (!dvr_seed)
    return;
  kirino::time::TimestampOutput out;
  (void)pcr_time.normalize({dvr_seed->expanded_pcr90k, {}, {}, false}, out);
}

void ClockJournal::discontinuity() {
  analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  head_pts_count = 0;
  if (pf_generation == UINT64_MAX)
    throw Limit{};
  ++pf_generation;
  repeats = {};
  has_break = origin_continuity_lost = true;
  origin_pcr.reset();
  origin_clock.reset();
  available = false;
  pending_utc.clear();
  pes.clear();
  last_pcr_raw.reset();
  pcr_time.reset();
  seed_pcr_time();
  recent_count = recent_head = 0;
  if (!intervals.empty() && !intervals.back().state.has_pcr) {
    ensure_interval();
    changed();
    return;
  }
  if (serial == UINT64_MAX)
    throw Limit{};
  while (intervals.size() >= 256) {
    auto old = intervals.front().state.view.id;
    intervals.pop_front();
    while (!points.empty() && points.front()->point.interval_id == old)
      points.pop_front();
    while (!anchors.empty() && anchors.front()->view.interval_id == old)
      anchors.pop_front();
  }
  Interval entry;
  entry.reservation = std::make_unique<Reservation>(
      analysis.budget, Usage{0, sizeof(Interval) + 64, sizeof(Interval) + 64, 0});
  entry.state.view.id = ++serial;
  entry.state.view.observation = analysis.summary.observation;
  entry.state.view.service = service;
  entry.state.view.kind = KIRINO_TRANSPORT_TS;
  entry.state.view.value.ts.pcr_pid = pcr_pid;
  intervals.push_back(std::move(entry));
  changed();
}

bool ClockJournal::reclaim_points() {
  if (analysis.config.mode != KIRINO_ANALYSIS_CONTINUOUS || points.size() < 2)
    return false;
  const auto keep = points.size() / 2;
  while (points.size() > keep)
    points.pop_front();
  has_break = true;
  changed();
  analysis.summary.clock_mapping = acquisition();
  analysis.summary.clock_mapping_revision = revision;
  return true;
}

void ClockJournal::pressure() {
  analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_LIMIT);
  head_pts_count = 0;
  if (pf_generation == UINT64_MAX)
    throw Limit{};
  ++pf_generation;
  repeats = {};
  while (drop_pf()) {
  }
  origin_pcr.reset();
  origin_clock.reset();
  points.clear();
  anchors.clear();
  intervals.clear();
  pending_utc.clear();
  pes.clear();
  last_pcr_raw.reset();
  pcr_time.reset();
  seed_pcr_time();
  recent_count = recent_head = 0;
  available = false;
  limited = true;
  has_break = origin_continuity_lost = true;
  changed();
}

void ClockJournal::reset(uint64_t offset) {
  analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  head_pts_count = 0;
  origin_pcr.reset();
  origin_clock.reset();
  origin_interval = 0;
  points.clear();
  anchors.clear();
  intervals.clear();
  pending_utc.clear();
  pes.clear();
  pf.clear();
  repeats = {};
  evicted_pf_services = {};
  evicted_pf_count = 0;
  evicted_l_count = 0;
  evicted_l = {};
  invalidate_history();
  sid = tsid = 0;
  onid.reset();
  pcr_pid = 0x1fff;
  service = {};
  track_count = 0;
  tracks = {};
  origin_set = false;
  first_packet = false;
  first_offset(offset);
  has_break = origin_continuity_lost = limited = available = false;
  last_pcr_raw.reset();
  pcr_time.reset();
  if (dvr_seed && offset > dvr_seed->bootstrap_begin) {
    dvr_seed.reset();
    analysis.dvr_recording_origin.reset();
  }
  seed_pcr_time();
  recent_count = recent_head = 0;
  changed();
}

KirinoAcquisitionItem ClockJournal::acquisition() const {
  if (limited)
    return {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  if (available)
    return {KIRINO_ACQUISITION_AVAILABLE, 0};
  if (!intervals.empty() && intervals.back().state.ambiguous)
    return {KIRINO_ACQUISITION_PARTIAL, KIRINO_ACQUISITION_REASON_CONFLICT};
  return {points.empty() && anchors.empty() ? KIRINO_ACQUISITION_UNOBSERVED
                                            : KIRINO_ACQUISITION_PARTIAL,
          KIRINO_ACQUISITION_REASON_INCOMPLETE};
}

void ClockJournal::refresh_available() {
  available = false;
  if (intervals.empty())
    return;
  auto &state = intervals.back().state;
  for (auto i = points.rbegin(); i != points.rend(); ++i) {
    if ((*i)->point.interval_id != state.view.id)
      break;
    if (project_clock(**i, &state).state == KIRINO_PROJECTION_KNOWN) {
      available = true;
      limited = false;
      return;
    }
  }
}

void ClockJournal::utc(const std::shared_ptr<const SectionData> &section, uint64_t offset,
                       uint8_t table) {
  if (table == 0x73 &&
      ((origin && !origin_continuity_lost) ||
       analysis.recording_origin.view().estimated_utc.valid ||
       analysis.recording_origin.accepts_unanchored_anchor()) &&
      !intervals.empty()) {
    // A TOT names the second the section was sent in: [TOT, TOT + 1 s).
    const auto seconds = std::get<kirino::si::TotSnapshot>(section->parsed).unix_time_seconds;
    analysis.recording_origin.observe_utc_anchor({analysis.summary.observation.source,
                                                  service,
                                                  offset,
                                                  {seconds, 1, 0, true},
                                                  {seconds + 1, 1, 0, true},
                                                  origin_continuity(),
                                                  origin && !origin_continuity_lost,
                                                  {1, 1, 0, true}});
  }
  if (intervals.empty() || !intervals.back().state.has_pcr)
    return;
  std::optional<PCRPoint> left, right;
  for (size_t n = 0; n < recent_count; ++n) {
    const auto &p = recent_pcr[(recent_head + n) % recent_pcr.size()];
    if (p.interval != intervals.back().state.view.id)
      continue;
    if (p.offset < offset)
      left = p;
    else {
      right = p;
      break;
    }
  }
  if (!left)
    return;
  PendingUTC value;
  value.section = section;
  value.offset = offset;
  value.before_offset = left->offset;
  value.interval = left->interval;
  value.before = left->time;
  value.utc = std::get<kirino::si::TotSnapshot>(section->parsed).unix_time_seconds;
  value.table = table;
  if (right) {
    finish_utc(value, *right);
    return;
  }
  while (pending_utc.size() >= 16)
    pending_utc.pop_front();
  value.reservation = std::make_unique<Reservation>(
      analysis.budget, Usage{0, sizeof(PendingUTC) + 64, sizeof(PendingUTC) + 64, 0});
  pending_utc.push_back(std::move(value));
  changed();
}

void ClockJournal::drop_anchor() {
  const auto id = anchors.front()->view.interval_id;
  anchors.pop_front();
  auto interval = std::find_if(intervals.begin(), intervals.end(),
                               [&](const auto &i) { return i.state.view.id == id; });
  if (interval == intervals.end())
    return;
  auto &state = interval->state;
  state.utc_lower_offset = INT64_MIN;
  state.utc_upper_offset = INT64_MAX;
  state.has_utc = false;
  state.lower_witness = {};
  state.upper_witness = {};
  for (const auto &anchor : anchors) {
    const auto &a = anchor->view;
    if (a.interval_id != id)
      continue;
    int64_t utc = 0, upper = 0, low = 0, high = 0;
    if (!kirino::time::rescale_to_microseconds(a.value.ts.utc.value, {1, 1}, utc) ||
        !checked_add(utc, 1000000, upper) || !checked_sub(utc, a.value.ts.after_pcr.value, low) ||
        !checked_sub(upper, a.value.ts.before_pcr.value, high))
      continue;
    if (!state.has_utc || low > state.utc_lower_offset) {
      state.utc_lower_offset = low;
      state.lower_witness = a;
    }
    if (!state.has_utc || high < state.utc_upper_offset) {
      state.utc_upper_offset = high;
      state.upper_witness = a;
    }
    state.has_utc = true;
  }
  state.anchor_evicted = !state.has_utc;
  state.ambiguous = state.has_utc && state.utc_lower_offset >= state.utc_upper_offset;
}

bool ClockJournal::drop_pf() {
  if (pf.empty())
    return false;
  const auto old_service = pf.front()->service;
  bool seen = false;
  for (size_t i = 0; i < evicted_pf_count; ++i)
    seen |= evicted_pf_services[i].value == old_service.value &&
            evicted_pf_services[i].source.value == old_service.source.value;
  if (!seen) {
    if (evicted_pf_count == evicted_pf_services.size()) {
      std::rotate(evicted_pf_services.begin(), evicted_pf_services.begin() + 1,
                  evicted_pf_services.end());
      --evicted_pf_count;
    }
    evicted_pf_services[evicted_pf_count++] = old_service;
  }
  const auto &old = *pf.front();
  if (old.eit_pid == 0x27 && old.receive_upper_us) {
    bool known = false;
    for (size_t i = 0; i < evicted_l_count; ++i)
      known |= evicted_l[i].service.value == old.service.value &&
               evicted_l[i].service.source.value == old.service.source.value &&
               evicted_l[i].onid == old.onid && evicted_l[i].tsid == old.tsid;
    if (!known) {
      if (evicted_l_count == evicted_l.size()) {
        std::rotate(evicted_l.begin(), evicted_l.begin() + 1, evicted_l.end());
        --evicted_l_count;
      }
      evicted_l[evicted_l_count++] = {
          old.service,          old.onid, old.tsid, old.sid, old.interval_id, old.offset,
          *old.receive_upper_us};
    }
  }
  pf.pop_front();
  invalidate_history();
  return true;
}

KirinoServiceID ClockJournal::pf_service(const TableKey &key, uint64_t offset) const {
  if (key.id != 0x4e || !analysis.current_pat || analysis.current_pat->extension != key.tsid)
    return {};
  uint16_t wanted = selected_sid.value_or(analysis.selected_sid);
  bool member = false;
  const auto &pat = analysis.tables.at(*analysis.current_pat);
  for (const auto &[number, section] : pat.published) {
    (void)number;
    for (auto [id, pid] :
         std::get<kirino::broadcast::ProgramAssociationSection>(section.data->parsed).programs) {
      (void)pid;
      if (!wanted && id)
        wanted = id;
      if (id == key.extension)
        member = true;
    }
  }
  if (!member || wanted != key.extension)
    return {};
  if (!analysis.program_authority)
    return analysis.identity->catalog->service(analysis.roster_owner, {key.tsid, key.extension});
  for (auto i = analysis.program_authority->program_history.rbegin();
       i != analysis.program_authority->program_history.rend(); ++i) {
    if (i->offset > offset ||
        i->observation.source.value != analysis.summary.observation.source.value ||
        i->observation.acquisition_epoch != analysis.summary.observation.acquisition_epoch)
      continue;
    for (const auto &service : i->content->services)
      if (service.transport.value.ts.transport_stream_id == key.tsid &&
          service.transport.value.ts.service_id == key.extension)
        return service.id;
    return {};
  }
  return {};
}

void ClockJournal::reobserve_pf(const TableKey &key, uint64_t offset, uint8_t number) {
  const auto proof = pf_service(key, offset);
  if (!proof.value)
    return;
  const auto &table = pf_table(analysis.tables.at(key));
  if (table.published.empty() || table.published.size() > 2 || number > 1)
    return;
  std::array<std::shared_ptr<const SectionData>, 2> sections;
  uint8_t wanted = 0;
  for (const auto &[n, section] : table.published) {
    if (n > 1)
      return;
    sections[n] = section.data;
    wanted |= uint8_t(1u << n);
  }
  for (const auto &old : pf) {
    if (!old->receive_upper_us && old->clock_generation != pf_generation)
      continue;
    if (old->service.value != proof.value || old->service.source.value != proof.source.value ||
        old->tsid != key.tsid || old->onid != key.onid || old->sid != key.extension ||
        old->eit_pid != key.pid || old->version != table.published_version)
      continue;
    bool same_nodes = old->content->owners.size() == table.published.size();
    for (const auto &[n, section] : table.published) {
      (void)n;
      same_nodes &= std::find(old->content->owners.begin(), old->content->owners.end(),
                              section.data) != old->content->owners.end();
    }
    if (same_nodes)
      return;
  }
  auto &repeat = repeats[key.pid == 0x27 ? 1 : 0];
  if (repeat.key != key || repeat.service.value != proof.value ||
      repeat.service.source.value != proof.source.value || repeat.sections != sections) {
    repeat.key = key;
    repeat.service = proof;
    repeat.sections = sections;
    repeat.mask = 0;
  }
  repeat.mask |= uint8_t(1u << number);
  if (repeat.mask == wanted) {
    remember_pf(key, offset);
    repeat.sections = {};
    repeat.mask = 0;
  }
}

void ClockJournal::remember_pf(const TableKey &key, uint64_t offset) {
  const auto proof = pf_service(key, offset);
  if (!proof.value)
    return;
  ensure_interval();
  const auto &table = pf_table(analysis.tables.at(key));
  const auto version = table.published_version;
  for (const auto &old : pf)
    if (old->service.value == proof.value && old->service.source.value == proof.source.value &&
        old->tsid == key.tsid && old->onid == key.onid && old->sid == key.extension &&
        old->offset == offset && old->version == version && old->eit_pid == key.pid)
      return;
  while (pf.size() >= 256)
    drop_pf();
  invalidate_history();
  cache.reset();
  for (;;) {
    try {
      auto value = std::make_shared<PFPublication>();
      value->observation = analysis.summary.observation;
      value->eit_pid = key.pid;
      value->service = proof;
      value->tsid = key.tsid;
      value->onid = key.onid;
      value->sid = key.extension;
      value->offset = offset;
      value->sequence = analysis.sequence;
      value->version = version;
      for (const auto &[number, section] : table.published)
        if (number < value->section_offsets.size())
          value->section_offsets[number] = section.offset;
      value->interval_id = intervals.back().state.view.id;
      value->clock_generation = pf_generation;
      if (proof.value == service.value && proof.source.value == service.source.value)
        value->receive_upper_us = pf_receive_time(offset, value->interval_id);
      value->content = analysis.pf_content(key, proof);
      value->reservation = std::make_unique<Reservation>(
          analysis.budget, Usage{0, sizeof(PFPublication) + 64, sizeof(PFPublication) + 64, 0});
      pf.push_back(std::move(value));
      changed();
      return;
    } catch (const Limit &) {
      if (reclaim_points())
        continue;
      if (!drop_pf())
        throw;
    }
  }
}

std::optional<int64_t> ClockJournal::pf_receive_time(uint64_t offset, uint64_t interval) const {
  const PCRPoint *right = nullptr;
  for (size_t n = 0; n < recent_count; ++n) {
    const auto &p = recent_pcr[(recent_head + n) % recent_pcr.size()];
    if (p.interval == interval && p.offset >= offset && (!right || p.offset < right->offset))
      right = &p;
  }
  return right ? std::optional<int64_t>(right->time) : std::nullopt;
}

void ClockJournal::resolve_pf() {
  for (auto &old : pf) {
    if (old->receive_upper_us || old->clock_generation != pf_generation ||
        old->service.value != service.value || old->service.source.value != service.source.value)
      continue;
    auto upper = pf_receive_time(old->offset, old->interval_id);
    if (!upper)
      continue;
    auto value = std::make_shared<PFPublication>();
    value->observation = old->observation;
    value->eit_pid = old->eit_pid;
    value->tsid = old->tsid;
    value->onid = old->onid;
    value->sid = old->sid;
    value->service = old->service;
    value->offset = old->offset;
    value->sequence = old->sequence;
    value->version = old->version;
    value->interval_id = old->interval_id;
    value->clock_generation = old->clock_generation;
    value->receive_upper_us = upper;
    value->section_offsets = old->section_offsets;
    value->content = old->content;
    value->reservation = std::make_unique<Reservation>(
        analysis.budget, Usage{0, sizeof(PFPublication) + 64, sizeof(PFPublication) + 64, 0});
    invalidate_history();
    old = std::move(value);
    changed();
  }
}

std::shared_ptr<const PFHistory> ClockJournal::history() {
  if (!history_cache) {
    auto out = std::make_shared<PFHistory>();
    out->publications.assign(pf.begin(), pf.end());
    out->evicted_l.assign(evicted_l.begin(), evicted_l.begin() + evicted_l_count);
    out->evicted_services.assign(evicted_pf_services.begin(),
                                 evicted_pf_services.begin() + evicted_pf_count);
    auto bytes = sizeof(PFHistory) + 64 +
                 out->publications.capacity() * sizeof(out->publications[0]) +
                 out->evicted_services.capacity() * sizeof(KirinoServiceID) +
                 out->evicted_l.capacity() * sizeof(PFEviction);
    out->reservation = std::make_unique<Reservation>(analysis.budget, Usage{0, bytes, bytes, 0});
    history_cache = std::move(out);
  }
  return history_cache;
}

KirinoClockSnapshot *ClockJournal::snapshot() {
  if (cache) {
    kirino_clock_snapshot_retain(cache.get());
    return cache.get();
  }
  auto handle =
      std::make_unique<Reservation>(analysis.budget, Usage{0, 0, sizeof(Reservation) + 64, 1});
  for (;;) {
    try {
      count_work(Work::clock_snapshot);
      auto out = std::make_unique<KirinoClockSnapshot>();
      out->budget = analysis.budget;
      out->states.reserve(intervals.size());
      out->intervals.reserve(intervals.size());
      out->anchors.reserve(anchors.size());
      out->points.reserve(points.size());
      out->evidence.reserve(points.size());
      for (const auto &i : intervals) {
        out->states.push_back(i.state);
        out->intervals.push_back(i.state.view);
      }
      for (const auto &a : anchors)
        out->anchors.push_back(a->view);
      for (const auto &p : points) {
        out->evidence.push_back(p);
        auto interval = std::find_if(out->states.begin(), out->states.end(), [&](const auto &i) {
          return i.view.id == p->point.interval_id;
        });
        out->points.push_back(
            project_clock(*p, interval == out->states.end() ? nullptr : &*interval));
      }
      auto bytes = sizeof(KirinoClockSnapshot) + 64 +
                   out->states.capacity() * sizeof(IntervalState) +
                   out->intervals.capacity() * sizeof(KirinoClockIntervalView) +
                   out->anchors.capacity() * sizeof(KirinoClockAnchorView) +
                   out->points.capacity() * sizeof(KirinoClockPointView) +
                   out->evidence.capacity() * sizeof(out->evidence[0]);
      out->reservation = std::make_unique<Reservation>(analysis.budget, Usage{0, bytes, bytes, 0});
      auto &v = out->view;
      v.observation = analysis.summary.observation;
      v.recording_origin = analysis.recording_origin_view();
      v.revision = revision;
      v.acquisition = acquisition();
      v.origin_observed = origin;
      v.intervals = out->intervals.data();
      v.interval_count = out->intervals.size();
      v.anchors = out->anchors.data();
      v.anchor_count = out->anchors.size();
      v.points = out->points.data();
      v.point_count = out->points.size();
      out->handle_reservation = std::move(handle);
      cache.reset(out.release());
      kirino_clock_snapshot_retain(cache.get());
      return cache.get();
    } catch (const Limit &) {
      if (!reclaim_points())
        throw;
    }
  }
}

KirinoClockPublication *ClockJournal::publication() {
  if (publication_cache) {
    kirino_clock_publication_retain(publication_cache.get());
    return publication_cache.get();
  }
  count_work(Work::clock_publication);
  auto out = std::make_unique<KirinoClockPublication>();
  out->observation = analysis.summary.observation;
  out->revision = revision;
  out->journal = journal;
  for (size_t n = 0; n < recent_count; ++n) {
    auto offset = recent_pcr[(recent_head + n) % recent_pcr.size()].offset;
    if (!out->observation_floor || offset < *out->observation_floor)
      out->observation_floor = offset;
  }
  out->budget = analysis.budget;
  if (!points.empty()) {
    out->first_serial = points.front()->retained_serial;
    out->last_serial = points.back()->retained_serial;
  }
  out->intervals.reserve(intervals.size());
  for (auto &i : intervals) {
    // Byte comparison can cause an extra node on padding changes; it cannot
    // hide any changed evidence field. Immutable nodes never alias mutable
    // state.
    if (!i.published || std::memcmp(&i.state, &i.published->state, sizeof(i.state))) {
      auto node = std::make_shared<KirinoPublishedInterval>();
      node->state = i.state;
      node->reservation =
          std::make_unique<Reservation>(analysis.budget, Usage{0, 0, sizeof(*node) + 64, 0});
      i.published = std::move(node);
    }
    out->intervals.push_back(i.published);
  }
  out->recording_origin = analysis.recording_origin_view();
  out->source_origin_proven = out->recording_origin.precision == KIRINO_RECORDING_PRECISION_BOUNDED;
  out->reservation = std::make_unique<Reservation>(
      analysis.budget,
      Usage{0, 0, sizeof(*out) + 64 + out->intervals.capacity() * sizeof(out->intervals[0]), 1});
  publication_cache.reset(out.release());
  kirino_clock_publication_retain(publication_cache.get());
  return publication_cache.get();
}

std::shared_ptr<const KirinoClockEvidence>
ClockJournal::packet_evidence(uint64_t offset, uint16_t pid, uint64_t pts) const {
  std::shared_ptr<const KirinoClockEvidence> found;
  for (auto i = points.rbegin(); i != points.rend(); ++i) {
    const auto &p = **i;
    if (p.point.physical_offset == offset && p.ts().pid == pid && p.ts().raw_pts == pts) {
      if (found)
        return {};
      found = *i;
    }
  }
  return found;
}

KirinoTime ClockJournal::observation_time(uint64_t offset, const KirinoClockEvidence &e) const {
  const auto *root = e.origin ? e.origin.get() : &e;
  if (root->journal != journal ||
      e.point.observation.source.value != analysis.summary.observation.source.value ||
      e.point.observation.acquisition_epoch != analysis.summary.observation.acquisition_epoch)
    return {};
  const PCRPoint *before = nullptr, *after = nullptr;
  for (size_t n = 0; n < recent_count; ++n) {
    const auto &p = recent_pcr[n];
    if (p.interval != e.point.interval_id)
      continue;
    if (p.offset <= offset && (!before || p.offset > before->offset))
      before = &p;
    if (p.offset >= offset && (!after || p.offset < after->offset))
      after = &p;
  }
  int64_t native = 0;
  if (!before || !after || after->time < before->time ||
      !checked_sub(after->time, e.clock_offset_us, native))
    return {};
  auto result = micros(native);
  result.epoch = e.native_epoch;
  return result;
}
} // namespace kirino::timing

extern "C" KirinoStatus kirino_analysis_clock_snapshot(KirinoAnalysis *a,
                                                       KirinoClockSnapshot **out) {
  if (out)
    *out = nullptr;
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    if (a->ts() && a->ts()->clocks) {
      *out = a->ts()->clocks->snapshot();
      return KIRINO_OK;
    }
    if (a->mmt()) {
      if (auto value = a->mmt()->clock_snapshot()) {
        *out = value;
        return KIRINO_OK;
      }
    }
    const auto summary = a->ts() ? a->ts()->summary : a->mmt()->summary();
    auto budget = a->budget();
    auto allocation =
        reserve_clock(budget, {0, 0, sizeof(KirinoClockSnapshot) + clock_allocation_overhead, 1});
    auto value = std::make_unique<KirinoClockSnapshot>();
    value->view.observation = summary.observation;
    value->view.acquisition = summary.clock_mapping;
    value->budget = std::move(budget);
    value->reservation = std::move(allocation);
    *out = value.release();
    return KIRINO_OK;
  });
}

extern "C" const KirinoClockSnapshotView *kirino_clock_snapshot_view(const KirinoClockSnapshot *s) {
  return s ? &s->view : nullptr;
}

extern "C" void kirino_clock_snapshot_retain(KirinoClockSnapshot *s) {
  if (s)
    ++s->refs;
}

extern "C" void kirino_clock_snapshot_release(KirinoClockSnapshot *s) {
  if (s && !--s->refs)
    delete s;
}

extern "C" KirinoStatus kirino_analysis_clock_publication(KirinoAnalysis *a,
                                                          KirinoClockPublication **out) {
  if (out)
    *out = nullptr;
  if (!a || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    if (a->mmt()) {
      *out = a->mmt()->clock_publication();
      return *out ? KIRINO_OK : KIRINO_UNSUPPORTED;
    }
    if (!a->ts()->clocks)
      return KIRINO_UNSUPPORTED;
    *out = a->ts()->clocks->publication();
    return KIRINO_OK;
  });
}

extern "C" void kirino_clock_publication_retain(KirinoClockPublication *p) {
  if (p)
    ++p->refs;
}

extern "C" void kirino_clock_publication_release(KirinoClockPublication *p) {
  if (p && !--p->refs)
    delete p;
}

extern "C" const KirinoRecordingOriginView *
kirino_clock_publication_recording_origin(const KirinoClockPublication *p) {
  return p ? &p->recording_origin : nullptr;
}
