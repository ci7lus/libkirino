// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "clock_map.hpp"
#include "input/input_internal.hpp"
#include "transport/pes_timestamp.hpp"
#include <algorithm>
using namespace kirino::timing;
using namespace kirino::analysis;

namespace {
struct WirePCR {
  uint64_t base;
  uint16_t extension;
};

std::optional<WirePCR> read_pcr(std::span<const uint8_t> p) {
  if (!(p[3] & 0x20) || p[4] < 7 || p[4] > 183 || !(p[5] & 0x10))
    return {};
  auto extension = uint16_t(((p[10] & 1) << 8) | p[11]);
  return WirePCR{(uint64_t(p[6]) << 25) | (uint64_t(p[7]) << 17) | (uint64_t(p[8]) << 9) |
                     (uint64_t(p[9]) << 1) | (p[10] >> 7),
                 extension};
}

std::optional<int64_t> normalize_pcr(kirino::time::TimestampNormalizer &time, WirePCR p) {
  kirino::time::TimestampOutput normalized;
  int64_t ticks = 0, us = 0;
  if (time.normalize({int64_t(p.base), {}, {}, false}, normalized) !=
          kirino::time::NormalizeStatus::ok ||
      !normalized.pts_ticks || *normalized.pts_ticks > INT64_MAX / 300 ||
      !checked_add(*normalized.pts_ticks * 300, p.extension, ticks) ||
      !kirino::time::rescale_to_microseconds(ticks, {1, 27000000}, us))
    return {};
  return us;
}
} // namespace

void ClockJournal::configure() {
  auto retire = [&] {
    if (!service.value)
      return;
    service = {};
    sid = tsid = 0;
    pcr_pid = 0x1fff;
    tracks = {};
    track_count = 0;
    onid.reset();
    discontinuity();
    changed();
  };
  if (!analysis.current_pat) {
    retire();
    return;
  }
  auto pat = analysis.tables.find(*analysis.current_pat);
  if (pat == analysis.tables.end()) {
    retire();
    return;
  }
  uint16_t wanted = selected_sid.value_or(analysis.selected_sid);
  std::optional<uint16_t> pmt_pid;
  for (const auto &[number, section] : pat->second.published) {
    (void)number;
    for (auto [id, pid] :
         std::get<kirino::broadcast::ProgramAssociationSection>(section.data->parsed).programs) {
      if (!id || (wanted && id != wanted))
        continue;
      wanted = id;
      pmt_pid = pid;
      break;
    }
    if (pmt_pid)
      break;
  }
  if (!pmt_pid) {
    retire();
    return;
  }
  const Table *table = nullptr;
  for (const auto &[key, candidate] : analysis.tables)
    if (key.id == 2 && key.pid == *pmt_pid && key.extension == wanted &&
        !candidate.published.empty()) {
      table = &candidate;
      break;
    }
  if (!table) {
    retire();
    return;
  }
  KirinoServiceID next_service{};
  if (analysis.program_authority) {
    if (!table->identities) {
      retire();
      return;
    }
    next_service = table->identities->service;
  } else
    next_service = analysis.identity->catalog->service(analysis.roster_owner,
                                                       {analysis.current_pat->extension, wanted});
  if (!next_service.value) {
    retire();
    return;
  }
  std::array<Track, 256> next{};
  size_t count = 0;
  int pcr = -1;
  for (const auto &[number, section] : table->published) {
    (void)number;
    const auto &pmt = std::get<kirino::broadcast::ProgramMapSection>(section.data->parsed);
    if (pcr >= 0 && pcr != pmt.pcr_pid) {
      retire();
      return;
    }
    pcr = pmt.pcr_pid;
    for (const auto &component : pmt.components) {
      // Section data has no PES timestamps or A/V continuity to observe.
      const auto type = component.stream_type;
      if (type == 0x05 || type == 0x0d || type == 0x13)
        continue;
      if (std::any_of(next.begin(), next.begin() + count,
                      [&](const auto &track) { return track.pid == component.elementary_pid; }))
        continue;
      if (count == next.size())
        throw Limit{};
      KirinoTrackID id{};
      if (analysis.program_authority) {
        for (const auto &proof : table->identities->tracks)
          if (proof.pid == component.elementary_pid && proof.stream_type == component.stream_type)
            id = proof.id;
      } else
        id = analysis.identity->catalog
                 ->track(analysis.roster_owner, {{analysis.current_pat->extension, wanted},
                                                 component.elementary_pid,
                                                 component.stream_type})
                 .id;
      if (!id.value) {
        retire();
        return;
      }
      const bool media = type == 1 || type == 2 || type == 0x1b || type == 0x24 || type == 3 ||
                         type == 4 || type == 0x0f || type == 0x11;
      next[count++] = {component.elementary_pid, id, media};
    }
  }
  std::optional<uint16_t> next_onid;
  for (const auto &[key, candidate] : analysis.tables) {
    if (key.id != 0x42 || key.extension != analysis.current_pat->extension)
      continue;
    for (const auto &[number, section] : candidate.published) {
      (void)number;
      const auto &sdt = std::get<kirino::si::SdtSnapshot>(section.data->parsed);
      for (const auto &entry : sdt.services)
        if (entry.service_id == wanted)
          next_onid = sdt.original_network_id;
    }
  }
  std::sort(next.begin(), next.begin() + count, [](auto a, auto b) { return a.pid < b.pid; });
  const bool changed_program = sid != wanted || tsid != analysis.current_pat->extension ||
                               pcr_pid != pcr || count != track_count || next != tracks ||
                               service.value != next_service.value ||
                               (onid && next_onid && onid != next_onid);
  if (!changed_program) {
    if (onid != next_onid) {
      onid = next_onid;
      changed();
    }
    return;
  }
  const bool existed = service.value != 0;
  size_t continuing_media = 0;
  bool compatible_tracks = true;
  for (size_t n = 0; n < count; ++n) {
    auto old = std::find_if(tracks.begin(), tracks.begin() + track_count,
                            [&](const auto &track) { return track.pid == next[n].pid; });
    if (old == tracks.begin() + track_count)
      continue;
    compatible_tracks &= *old == next[n];
    if (*old == next[n] && old->media)
      ++continuing_media;
  }
  const bool continuous = existed && sid == wanted && tsid == analysis.current_pat->extension &&
                          pcr_pid == pcr && service.value == next_service.value &&
                          !(onid && next_onid && onid != next_onid) && compatible_tracks &&
                          continuing_media != 0;
  if (continuous && head_pts_count && !analysis.recording_origin.view().media_origin.valid &&
      (continuing_media != size_t(std::count_if(tracks.begin(), tracks.begin() + track_count,
                                                [](const auto &track) { return track.media; })) ||
       continuing_media != size_t(std::count_if(next.begin(), next.begin() + count,
                                                [](const auto &track) { return track.media; })))) {
    // A reduced roster cannot certify first timestamps still missing from the head.
    origin_continuity_lost = true;
    head_pts_count = 0;
    analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
  }
  if (continuous)
    std::erase_if(pes, [&](const auto &entry) {
      return std::none_of(next.begin(), next.begin() + count,
                          [&](const auto &track) { return track.pid == entry.first; });
    });
  else
    pes.clear();
  sid = wanted;
  tsid = analysis.current_pat->extension;
  pcr_pid = uint16_t(pcr);
  service = next_service;
  track_count = count;
  tracks = next;
  onid = next_onid;
  if (existed && !continuous)
    discontinuity();
  else if (!existed) {
    ensure_interval();
    if (origin_pcr && origin && !has_break && origin_pcr->pid == pcr_pid) {
      auto &state = intervals.back().state;
      state.has_pcr = true;
      state.view.value.ts.begin = micros(origin_pcr->first.time);
      state.view.value.ts.end = micros(origin_pcr->last.time);
      state.view.kind = KIRINO_TRANSPORT_TS;
      state.view.value.ts.first_pcr_offset = origin_pcr->first.offset;
      state.view.value.ts.last_pcr_offset = origin_pcr->last.offset;
      origin_clock = origin_pcr->first.time;
      origin_interval = state.view.id;
      pcr_time = origin_pcr->time;
      last_pcr_raw = origin_pcr->raw;
      for (size_t n = 0; n < recent_count; ++n)
        recent_pcr[(recent_head + n) % recent_pcr.size()].interval = state.view.id;
      resolve_pf();
    } else
      recent_count = recent_head = 0;
    origin_pcr.reset();
  }
  changed();
}

void ClockJournal::finish_utc(const PendingUTC &p, const PCRPoint &right) {
  if (p.interval != right.interval || p.offset <= p.before_offset || p.offset >= right.offset ||
      right.time < p.before)
    return;
  auto found = std::find_if(intervals.begin(), intervals.end(),
                            [&](const auto &i) { return i.state.view.id == p.interval; });
  if (found == intervals.end())
    return;
  int64_t utc = 0, upper = 0, low_offset = 0, high_offset = 0;
  if (!kirino::time::rescale_to_microseconds(p.utc, {1, 1}, utc) ||
      !checked_add(utc, 1000000, upper) || !checked_sub(utc, right.time, low_offset) ||
      !checked_sub(upper, p.before, high_offset))
    return;
  analysis.recording_origin.observe_clock_relation(
      {analysis.summary.observation.source, service, p.offset, micros(p.before), micros(right.time),
       (analysis.summary.observation.acquisition_epoch << 32) | p.interval});
  cache.reset();
  while (anchors.size() >= 4096)
    drop_anchor();
  auto anchor = std::make_shared<Anchor>();
  anchor->section = p.section;
  anchor->view = {p.interval,
                  p.offset,
                  KIRINO_TRANSPORT_TS,
                  {.ts = {p.before_offset,
                          right.offset,
                          {p.utc, 1, 0, true},
                          micros(p.before),
                          micros(right.time),
                          p.table}}};
  anchor->reservation = std::make_unique<Reservation>(
      analysis.budget, Usage{0, sizeof(Anchor) + 64, sizeof(Anchor) + 64, 0});
  anchors.push_back(std::move(anchor));
  auto &state = found->state;
  if (!state.has_utc || low_offset > state.utc_lower_offset) {
    state.utc_lower_offset = low_offset;
    state.lower_witness = anchors.back()->view;
  }
  if (!state.has_utc || high_offset < state.utc_upper_offset) {
    state.utc_upper_offset = high_offset;
    state.upper_witness = anchors.back()->view;
  }
  state.has_utc = true;
  state.anchor_evicted = false;
  state.ambiguous = state.utc_lower_offset >= state.utc_upper_offset;
  refresh_available();
  changed();
}

void ClockJournal::observe_pcr(uint64_t base, uint16_t ext, uint64_t offset) {
  const uint64_t mask = (uint64_t(1) << 33) - 1, half = uint64_t(1) << 32;
  if (last_pcr_raw) {
    auto delta = (base - *last_pcr_raw) & mask;
    if (delta >= half)
      discontinuity();
  }
  ensure_interval();
  auto normalized = normalize_pcr(pcr_time, {base, ext});
  if (!normalized) {
    discontinuity();
    return;
  }
  const auto us = *normalized;
  auto &state = intervals.back().state;
  if (!state.has_pcr) {
    state.view.value.ts.begin = micros(us);
    state.view.value.ts.first_pcr_offset = offset;
    state.has_pcr = true;
  }
  if (us < state.view.value.ts.begin.value) {
    discontinuity();
    return;
  }
  state.view.value.ts.end = micros(us);
  state.view.value.ts.last_pcr_offset = offset;
  last_pcr_raw = base;
  resolve_head_pts();
  PCRPoint right{state.view.id, offset, us};
  if (recent_count == recent_pcr.size()) {
    recent_head = (recent_head + 1) % recent_pcr.size();
    --recent_count;
  }
  recent_pcr[(recent_head + recent_count++) % recent_pcr.size()] = right;
  resolve_pf();
  for (auto it = pending_utc.begin(); it != pending_utc.end();) {
    if (it->interval == right.interval && it->offset < right.offset) {
      finish_utc(*it, right);
      it = pending_utc.erase(it);
    } else
      ++it;
  }
  refresh_available();
  changed();
}

ClockReservation ClockJournal::reserve_pts_evidence() {
  constexpr auto bytes = sizeof(KirinoClockEvidence) + clock_allocation_overhead;
  for (;;) {
    try {
      return reserve_clock(analysis.budget, {0, bytes, bytes, 0});
    } catch (const kirino::analysis::Limit &) {
      if (analysis.config.mode != KIRINO_ANALYSIS_CONTINUOUS || points.empty())
        throw;
      // Release a FIFO batch to leave room for upcoming points and their
      // decoded-frame proofs. External owners keep their budget charges.
      const auto keep = points.size() / 2;
      while (points.size() > keep)
        points.pop_front();
      has_break = true;
    }
  }
}

void ClockJournal::publish_pts(PES &header, uint16_t pid) {
  header.active = false;
  auto &b = header.data;
  auto flags = (b[7] >> 6) & 3;
  if (flags != 2 && flags != 3)
    return;
  if (b[8] < 5)
    return;
  auto pts = kirino::transport::read_pes_pts(std::span<const uint8_t, 5>(b.data() + 9, 5));
  if (!pts)
    return;
  if (origin && !origin_continuity_lost && head_pts_count < head_pts.size()) {
    const auto track = std::find_if(tracks.begin(), tracks.begin() + track_count,
                                    [&](auto t) { return t.pid == pid && t.media; });
    const auto previous = std::find_if(head_pts.begin(), head_pts.begin() + head_pts_count,
                                       [&](auto t) { return t.pid == pid; });
    if (track != tracks.begin() + track_count && previous == head_pts.begin() + head_pts_count)
      head_pts[head_pts_count++] = {pid, *pts, header.offset};
    resolve_head_pts();
  }
  if (intervals.empty() || !intervals.back().state.has_pcr)
    return;
  if (last_pcr_raw && ((*pts - *last_pcr_raw) & ((uint64_t(1) << 33) - 1)) == (uint64_t(1) << 32))
    return;
  auto candidate = pcr_time;
  kirino::time::TimestampOutput time;
  if (candidate.normalize({int64_t(*pts), {}, {}, false}, time) !=
          kirino::time::NormalizeStatus::ok ||
      !time.pts_us)
    return;
  cache.reset();
  while (points.size() >= 4096) {
    points.pop_front();
    has_break = true;
  }
  if (point_serial == UINT64_MAX)
    throw Limit{};
  auto allocation = reserve_pts_evidence();
  auto value = std::make_shared<KirinoClockEvidence>();
  value->budget = analysis.budget;
  value->reservation = std::move(allocation);
  value->journal = journal;
  value->retained_serial = ++point_serial;
  value->ts().tsid = tsid;
  value->ts().sid = sid;
  value->ts().pid = pid;
  value->ts().onid = onid;
  value->ts().raw_pts = *pts;
  value->ts().pts_offset = header.pts_offset;
  auto &p = value->point;
  p.kind = KIRINO_TRANSPORT_TS;
  p.value.ts = {tsid, sid, pid, *pts, header.pts_offset};
  p.observation = analysis.summary.observation;
  p.service = service;
  for (size_t n = 0; n < track_count; ++n)
    if (tracks[n].pid == pid)
      p.track = tracks[n].id;
  p.interval_id = intervals.back().state.view.id;
  p.physical_offset = header.offset;
  p.acquisition_sequence = header.sequence;
  value->begin_us = value->end_us = *time.pts_us;
  p.stamp = {value.get(), micros(*time.pts_us), 0, 0};
  points.push_back(std::move(value));
  refresh_available();
  changed();
}

void ClockJournal::observe_pes(std::span<const uint8_t> payload, uint64_t offset,
                               uint64_t payload_offset, uint64_t sequence, uint16_t pid, uint8_t cc,
                               bool start) {
  auto found = pes.find(pid);
  if (found == pes.end()) {
    if (!start)
      return;
    if (pes.size() >= 256)
      throw Limit{};
    PES value;
    value.reservation = std::make_unique<Reservation>(
        analysis.budget, Usage{0, sizeof(PES) + 96, sizeof(PES) + 96, 0});
    found = pes.emplace(pid, std::move(value)).first;
  }
  auto &h = found->second;
  h.continuity.remember(payload, cc, start);
  if (start) {
    h.used = 0;
    h.wanted = 9;
    h.offset = offset;
    h.pts_offset = 0;
    h.sequence = sequence;
    h.active = true;
  }
  if (!h.active)
    return;
  while (!payload.empty() && h.used < h.wanted) {
    auto n = std::min(payload.size(), h.wanted - h.used);
    if (h.used <= 9 && h.used + n > 9)
      h.pts_offset = payload_offset + 9 - h.used;
    std::copy_n(payload.begin(), n, h.data.begin() + h.used);
    h.used += n;
    payload = payload.subspan(n);
    payload_offset += n;
    if (h.used == 9 && h.wanted == 9) {
      auto &b = h.data;
      auto id = b[3];
      auto length = (unsigned(b[4]) << 8) | b[5];
      if (b[0] || b[1] || b[2] != 1 || !((id >= 0xc0 && id <= 0xef) || id == 0xbd) ||
          (b[6] & 0xc0) != 0x80 || (length && length < unsigned(3 + b[8]))) {
        h.active = false;
        return;
      }
      h.wanted = 9 + b[8];
      if (h.wanted > h.data.size()) {
        h.active = false;
        return;
      }
    }
  }
  if (h.used == h.wanted)
    publish_pts(h, pid);
}

void ClockJournal::observe(std::span<const uint8_t> packet, uint64_t offset, uint64_t sequence) {
  const bool first = !first_packet;
  if (!first_packet) {
    first_packet = true;
    if (origin && offset != (analysis.framer.stride() == 192 ? 4u : 0u)) {
      origin = false;
      changed();
    }
  }
  if (packet.size() != 188 || packet[0] != 0x47)
    return;
  auto pid = uint16_t(((packet[1] & 31) << 8) | packet[2]);
  if (!service.value) {
    const auto pcr = read_pcr(packet);
    if (first && origin && pcr) {
      origin_pcr.emplace();
      origin_pcr->pid = pid;
      if (dvr_seed) {
        kirino::time::TimestampOutput out;
        (void)origin_pcr->time.normalize({dvr_seed->expanded_pcr90k, {}, {}, false}, out);
      }
    }
    if (!origin_pcr || origin_pcr->pid != pid)
      return;
    auto &candidate = *origin_pcr;
    auto control = (packet[3] >> 4) & 3;
    const bool flag = (control & 2) && packet[4] && (packet[5] & 0x80);
    const int cc = packet[3] & 15;
    const size_t pos = (control & 2) ? 5 + packet[4] : 4;
    const bool has_payload = (control & 1) && pos < packet.size();
    const auto continuity =
        has_payload ? candidate.continuity.compare(packet.subspan(pos), cc, (packet[1] & 0x40) != 0)
                    : PayloadContinuity::next;
    if ((packet[1] & 0x80) || (packet[3] & 0xc0) || !control ||
        ((control & 2) && packet[4] > 183) || (!first && flag) ||
        continuity == PayloadContinuity::gap ||
        (pcr && candidate.raw &&
         ((pcr->base - *candidate.raw) & ((uint64_t(1) << 33) - 1)) >= (uint64_t(1) << 32)) ||
        ((control & 2) && packet[4] && (packet[5] & 0x10) && !pcr)) {
      has_break = origin_continuity_lost = true;
      analysis.recording_origin.lose_continuity(KIRINO_RECORDING_REASON_CONTINUITY_LOST);
      origin_pcr.reset();
      recent_count = recent_head = 0;
      return;
    }
    if (has_payload)
      candidate.continuity.remember(packet.subspan(pos), cc, (packet[1] & 0x40) != 0);
    if (!pcr)
      return;
    auto us = normalize_pcr(candidate.time, *pcr);
    if (!us || (candidate.raw && *us < candidate.last.time)) {
      origin_pcr.reset();
      recent_count = recent_head = 0;
      return;
    }
    PCRPoint value{0, offset + 6, *us};
    if (!candidate.raw)
      candidate.first = value;
    candidate.last = value;
    candidate.raw = pcr->base;
    if (recent_count == recent_pcr.size()) {
      recent_head = (recent_head + 1) % recent_pcr.size();
      --recent_count;
    }
    recent_pcr[(recent_head + recent_count++) % recent_pcr.size()] = value;
    return;
  }
  bool selected = pid == pcr_pid;
  for (size_t i = 0; i < track_count && !selected; ++i)
    selected = tracks[i].pid == pid;
  if (!selected)
    return;
  if ((packet[1] & 0x80) || (packet[3] & 0xc0)) {
    discontinuity();
    return;
  }
  auto control = (packet[3] >> 4) & 3;
  if (!control) {
    discontinuity();
    return;
  }
  size_t pos = 4;
  std::optional<WirePCR> pcr;
  if (control & 2) {
    auto length = packet[4];
    if (length > 183) {
      discontinuity();
      return;
    }
    pos = 5 + length;
    if (length && packet[5] & 0x80)
      discontinuity();
    if (length && (packet[5] & 0x10) && pid == pcr_pid) {
      pcr = read_pcr(packet);
      if (!pcr) {
        discontinuity();
        return;
      }
    }
  }
  bool duplicate = false;
  const bool has_payload = (control & 1) && pos < 188;
  if (has_payload) {
    auto previous = pes.find(pid);
    if (previous != pes.end()) {
      const auto continuity = previous->second.continuity.compare(
          packet.subspan(pos), packet[3] & 15, (packet[1] & 0x40) != 0);
      duplicate = continuity == PayloadContinuity::duplicate;
      if (continuity == PayloadContinuity::gap)
        discontinuity();
    }
  }
  if (pcr)
    observe_pcr(pcr->base, pcr->extension, offset + 6);
  if (has_payload && !duplicate)
    observe_pes(packet.subspan(pos), offset, offset + pos, sequence, pid, packet[3] & 15,
                (packet[1] & 0x40) != 0);
}

void ClockJournal::resolve_head_pts() {
  if (!origin || origin_continuity_lost || !last_pcr_raw || intervals.empty())
    return;
  const auto count = size_t(
      std::count_if(tracks.begin(), tracks.begin() + track_count, [](auto t) { return t.media; }));
  for (size_t i = 0; i < head_pts_count; ++i) {
    auto normalizer = pcr_time;
    kirino::time::TimestampOutput out;
    if (normalizer.normalize({int64_t(head_pts[i].pts), {}, {}, false}, out) !=
            kirino::time::NormalizeStatus::ok ||
        !out.pts_us)
      continue;
    const auto track = std::find_if(tracks.begin(), tracks.begin() + track_count,
                                    [&](const auto &t) { return t.pid == head_pts[i].pid; });
    if (track == tracks.begin() + track_count)
      continue;
    analysis.recording_origin.observe_head_media({analysis.summary.observation.source,
                                                  service,
                                                  {KIRINO_TRANSPORT_TS, {.ts = {tsid, sid}}},
                                                  track->id,
                                                  count,
                                                  head_pts[i].offset,
                                                  micros(*out.pts_us),
                                                  origin_continuity(),
                                                  true});
  }
}
