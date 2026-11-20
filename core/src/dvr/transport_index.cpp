// SPDX-License-Identifier: MPL-2.0
#include "transport_index.hpp"
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include <algorithm>

namespace kirino::dvr {
size_t TransportIndex::resident_bytes() const {
  return metadata_->storage() + analysis_->ts()->budget->usage().storage;
}

bool ProgramTableReceipt::complete(uint64_t retained) const {
  if (parts.size() != size_t(last) + 1)
    return false;
  for (const auto &[n, part] : parts)
    if (n > last || part.begin < retained)
      return false;
  return true;
}

uint64_t ProgramTableReceipt::begin() const {
  uint64_t result = UINT64_MAX;
  for (const auto &[n, p] : parts) {
    (void)n;
    result = std::min(result, p.begin);
  }
  return result;
}

TransportIndex::TransportIndex(KirinoSourceIdentity *identity, uint64_t id,
                               const KirinoDVRLimits &limits, std::shared_ptr<Budget> budget)
    : limits_(limits), dvr_id_(id), source_(kirino_source_identity_id(identity)),
      parent_(std::move(budget)), metadata_(std::make_shared<Budget>(size_t(limits.max_index_bytes),
                                                                     KIRINO_DVR_RESOURCE_INDEX)) {
  if (!limits.max_index_bytes || !limits.max_index_entries || !limits.max_snapshot_bytes)
    throw api::Error{KIRINO_INVALID_DATA};
  allocation_ = parent_->reserve(size_t(limits.max_index_bytes), LeaseKind::reservation);
  auto analysis_limit = std::min(size_t(limits.max_index_bytes / 2), size_t(65536));
  if (analysis_limit < 1024)
    throw api::Error{KIRINO_LIMIT};
  analysis_allocation_ = metadata_->reserve(analysis_limit, LeaseKind::reservation);
  control_allocation_ = metadata_->reserve(sizeof(KirinoAnalysis) + sizeof(analysis::TSState) +
                                           sizeof(TransportIndex));
  KirinoAnalysisConfig config{};
  config.identity = identity;
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_bytes = analysis_limit / 2;
  config.max_parsed_bytes = analysis_limit / 2;
  config.max_snapshot_bytes = analysis_limit;
  config.max_sections = std::min(uint64_t(256), limits.max_index_entries);
  analysis_ = std::make_unique<KirinoAnalysis>(config);
  analysis_->ts()->programs_only = true;
  for (auto pid : {0x11, 0x12, 0x14})
    analysis_->ts()->assembler.unsubscribe(uint16_t(pid));
  analysis_->ts()->program_table_receipt = [this](const auto &key, const auto &t, auto n,
                                                  auto begin,
                                                  auto end) { table(key, t, n, begin, end); };
}

void TransportIndex::table(const analysis::TableKey &key, const analysis::Table &table, uint8_t n,
                           uint64_t begin, uint64_t end) {
  auto update = [&](ProgramTableReceipt &receipt) {
    if (receipt.parts.empty() || receipt.key != key || receipt.version != table.published_version) {
      receipt.parts.clear();
      receipt.key = key;
      receipt.version = table.published_version;
    }
    receipt.last = uint8_t(table.published.size() - 1);
    const auto &node = table.published.at(n).data;
    receipt.parts[n] = {node, begin / 188 * 188, (end + 187) / 188 * 188};
  };
  if (key.id == 0) {
    if (pat_.key && *pat_.key != key) {
      for (auto &[service, program] : programs_) {
        (void)service;
        boundary(program);
      }
      programs_.clear();
    }
    update(pat_);
    if (!pat_.complete(retained_begin_))
      return;
    std::map<uint16_t, uint16_t> current;
    for (const auto &[number, part] : pat_.parts) {
      (void)number;
      const auto &section = std::get<broadcast::ProgramAssociationSection>(part.parsed->parsed);
      for (auto [service, pid] : section.programs)
        if (service)
          current.emplace(service, pid);
    }
    for (auto it = programs_.begin(); it != programs_.end();) {
      if (!current.contains(it->first) || current.at(it->first) != it->second.pmt_pid) {
        boundary(it->second);
        it = programs_.erase(it);
      } else
        ++it;
    }
    for (auto [service, pid] : current) {
      if (programs_.contains(service))
        continue;
      if (programs_.size() >= limits_.max_index_entries)
        throw api::Error{KIRINO_LIMIT};
      Program p;
      p.lease = metadata_->reserve(sizeof(Program) + 128);
      p.pmt_pid = pid;
      p.service = analysis_->ts()->identity->catalog->service(analysis_->ts()->roster_owner,
                                                              {key.extension, service});
      programs_.emplace(service, std::move(p));
    }
  } else if (key.id == 2) {
    auto it = programs_.find(key.extension);
    if (it == programs_.end() || it->second.pmt_pid != key.pid)
      return;
    auto &program = it->second;
    auto changed = !program.pmt.parts.empty() && program.pmt.version != table.published_version;
    if (changed)
      boundary(program);
    update(program.pmt);
    if (!program.pmt.complete(retained_begin_))
      return;
    std::map<uint16_t, uint8_t> streams;
    for (const auto &[number, part] : program.pmt.parts) {
      (void)number;
      const auto &section = std::get<broadcast::ProgramMapSection>(part.parsed->parsed);
      program.pcr_pid = section.pcr_pid;
      for (const auto &c : section.components)
        streams.emplace(c.elementary_pid, c.stream_type);
    }
    std::erase_if(streams, [](const auto &stream) {
      auto type = stream.second;
      return type != 0x02 && type != 0x1b && type != 0x0f;
    });
    for (auto track = program.tracks.begin(); track != program.tracks.end();)
      if (!streams.contains(track->first) || streams.at(track->first) != track->second->type)
        track = program.tracks.erase(track);
      else
        ++track;
    for (auto [pid, type] : streams)
      if (!program.tracks.contains(pid)) {
        if (program.tracks.size() >= limits_.max_index_entries)
          throw api::Error{KIRINO_LIMIT};
        program.tracks.emplace(pid, std::make_unique<Track>(type, metadata_));
      }
  }
}

void TransportIndex::boundary(Program &p) {
  if (p.epoch == UINT64_MAX)
    throw api::Error{KIRINO_LIMIT};
  if (boundaries_.size() >= limits_.max_index_entries)
    throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, boundaries_.size(),
                        limits_.max_index_entries);
  boundaries_.push_back(
      {p.service, p.epoch, current_offset_, metadata_->reserve(sizeof(Boundary) + 64)});
  ++p.epoch;
  p.epoch_start = current_offset_;
  p.clock.reset();
  p.pcr.reset();
  p.pcr_offset.reset();
  for (auto &[pid, t] : p.tracks) {
    (void)pid;
    t->pes = {};
    t->codec.reset();
    t->bootstrap.reset();
    t->cc.reset();
    t->has_previous = false;
  }
}

void TransportIndex::gap(uint64_t offset) {
  current_offset_ = offset;
  for (auto &[sid, program] : programs_) {
    (void)sid;
    boundary(program);
  }
  analysis_->ts()->assembler.reset();
  analysis_->ts()->partial_kinds.clear();
  for (auto &[key, table] : analysis_->ts()->tables) {
    (void)key;
    table.pending.clear();
  }
  pat_.parts.clear();
  for (auto &[sid, program] : programs_) {
    (void)sid;
    program.pmt.parts.clear();
  }
  ++revision_;
}

std::optional<int64_t> TransportIndex::timestamp(Program &p, uint64_t raw) {
  if (p.pcr) {
    auto delta = (raw - *p.pcr) & ((1ULL << 33) - 1);
    if (delta == (1ULL << 32))
      return {};
  }
  time::TimestampOutput out;
  if (p.clock.normalize({int64_t(raw), {}, {}, false}, out) != time::NormalizeStatus::ok)
    return {};
  return out.pts_ticks;
}

void TransportIndex::complete(Program &program, uint16_t pid, Track &track, uint64_t end) {
  auto &pes = track.pes;
  if (!pes.pts || !program.pcr || !program.pcr_offset || !pat_.complete(0) ||
      !program.pmt.complete(0))
    return;
  auto pts = timestamp(program, *pes.pts);
  if (!pts)
    return;
  auto proof =
      track.pes_bootstrap == UINT64_MAX
          ? AccessProof{}
          : track.codec.inspect(track.type, pes.payload(), pes.offset, track.pes_bootstrap);
  if (pes.offset < retained_begin_)
    return;
  std::optional<BootstrapProof> bootstrap;
  if (proof.random_access) {
    track.bootstrap = proof.bootstrap_offset;
    auto begin = std::min({pat_.begin(), program.pmt.begin(), proof.bootstrap_offset,
                           *program.pcr_offset, pes.offset});
    for (const auto &[track_pid, candidate] : program.tracks) {
      (void)track_pid;
      if (candidate->bootstrap)
        begin = std::min(begin, *candidate->bootstrap);
    }
    if (begin >= std::max(retained_begin_, program.epoch_start) &&
        pes.offset - begin <= limits_.max_bootstrap_bytes)
      bootstrap =
          BootstrapProof{begin, *program.pcr_offset, *program.pcr, program.expanded_pcr, true};
  } else {
    auto rap = std::find_if(points_.rbegin(), points_.rend(), [&](const auto &p) {
      return p.position.service.value == program.service.value &&
             p.position.timeline_epoch == program.epoch && p.pid == pid && p.random_access();
    });
    if (rap != points_.rend()) {
      bootstrap = rap->bootstrap;
      bootstrap->random_access = false;
    }
  }
  if (protected_window_ && points_.size() >= limits_.max_index_entries)
    throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, points_.size(),
                        limits_.max_index_entries);
  while (points_.size() >= limits_.max_index_entries)
    points_.pop_front();
  auto charge = metadata_->reserve(sizeof(AccessPoint) + 64);
  KirinoDVRPosition position{};
  position.dvr_id = dvr_id_;
  position.source = source_;
  position.timeline_epoch = program.epoch;
  position.service = program.service;
  position.index_revision = ++revision_;
  position.transport = KIRINO_DVR_TRANSPORT_TS;
  position.timescale = 90000;
  position.ts.pts90k = *pts;
  position.ts.pes_offset = pes.offset;
  points_.push_back({position, uint16_t(0), pid, pes.offset, end, *pes.pts, bootstrap,
                     track.type == 2 || track.type == 0x1b,
                     std::any_of(program.tracks.begin(), program.tracks.end(),
                                 [](const auto &entry) {
                                   return entry.second->type == 2 || entry.second->type == 0x1b;
                                 }),
                     std::move(charge)});
  minimum_retained_ = std::min(minimum_retained_, bootstrap ? bootstrap->begin : pes.offset);
  for (const auto &[sid, p] : programs_)
    if (&p == &program)
      points_.back().ts_service_id = sid;
}

void TransportIndex::trim(uint64_t begin) noexcept {
  retained_begin_ = begin;
  while (!boundaries_.empty() && boundaries_.front().offset < begin)
    boundaries_.pop_front();
  if (begin > minimum_retained_) {
    minimum_retained_ = UINT64_MAX;
    std::erase_if(points_, [&](const auto &p) { return p.pes_offset < begin; });
    for (auto &p : points_) {
      if (p.bootstrap && p.bootstrap->begin < begin)
        p.bootstrap.reset();
      minimum_retained_ =
          std::min(minimum_retained_, p.bootstrap ? p.bootstrap->begin : p.pes_offset);
    }
  }
  while (!spans_.empty() && spans_.front().normalized_begin + spans_.front().count * 188 <= begin)
    spans_.pop_front();
}

void TransportIndex::observe(std::span<const uint8_t> packet, uint64_t offset, uint64_t raw,
                             size_t stride, uint64_t retained_begin) {
  current_offset_ = offset;
  trim(retained_begin);
  if (!spans_.empty() && spans_.back().stride == stride &&
      spans_.back().raw_begin + spans_.back().count * stride == raw)
    ++spans_.back().count;
  else {
    if (spans_.size() >= limits_.max_index_entries)
      throw api::Error{KIRINO_LIMIT};
    spans_.push_back({raw, offset, 1, stride, metadata_->reserve(sizeof(RawSpan) + 64)});
  }
  auto status = kirino_analysis_feed(analysis_.get(), packet.data(), packet.size(), offset);
  if (status != KIRINO_OK)
    throw api::Error{status};
  // The shared framer is already synchronized, so consume this packet now.
  analysis_->ts()->pump(true);
  auto pid = uint16_t((packet[1] & 31) << 8 | packet[2]);
  bool has_payload = (packet[3] & 0x10) != 0;
  bool discontinuity = false;
  size_t at = 4;
  if (packet[3] & 0x20) {
    auto size = size_t(packet[4]);
    if (size > 183) {
      gap(offset);
      return;
    }
    at = 5 + size;
    discontinuity = size && (packet[5] & 0x80);
  }
  for (auto &[sid, program] : programs_) {
    (void)sid;
    if (discontinuity && (pid == program.pcr_pid || program.tracks.contains(pid)))
      boundary(program);
    if (pid == program.pcr_pid && (packet[3] & 0x20) && packet[4] >= 7 && (packet[5] & 0x10)) {
      uint64_t raw_pcr = uint64_t(packet[6]) << 25 | uint64_t(packet[7]) << 17 |
                         uint64_t(packet[8]) << 9 | uint64_t(packet[9]) << 1 | packet[10] >> 7;
      auto value = timestamp(program, raw_pcr);
      if (value) {
        program.pcr = raw_pcr;
        program.expanded_pcr = *value;
        program.pcr_offset = offset;
      }
    }
    auto found = program.tracks.find(pid);
    if (found == program.tracks.end() || !has_payload || at >= 188)
      continue;
    auto &track = *found->second;
    auto cc = uint8_t(packet[3] & 15);
    if (track.cc && cc == *track.cc && track.has_previous &&
        std::equal(packet.begin(), packet.end(), track.previous.begin()))
      continue;
    if ((packet[1] & 0x80) || (packet[3] & 0xc0)) {
      boundary(program);
      continue;
    }
    if (track.cc && cc != ((*track.cc + 1) & 15))
      boundary(program);
    track.cc = cc;
    std::copy(packet.begin(), packet.end(), track.previous.begin());
    track.has_previous = true;
    if (packet[1] & 0x40) {
      if (track.pes.active && !track.pes.completed && !track.pes.expected && track.pes.pts) {
        track.pes.completed = true;
        complete(program, pid, track, offset);
      }
      track.pes.begin(offset);
      track.pes_bootstrap = pat_.complete(retained_begin_) && program.pmt.complete(retained_begin_)
                                ? std::min(pat_.begin(), program.pmt.begin())
                                : UINT64_MAX;
    }
    auto before = track.pes.received;
    auto payload = packet.subspan(at);
    auto completed = track.pes.append(payload);
    if (track.type == 0x0f && track.pes.active && track.pes.payload_offset >= 9 &&
        track.pes.received > before && track.pes_bootstrap != UINT64_MAX) {
      auto begin = std::max(before, track.pes.payload_offset);
      auto end = std::min(track.pes.received, track.pes.expected.value_or(track.pes.received));
      if (begin < end)
        track.codec.appendAAC(payload.subspan(begin - before, end - begin),
                              {track.pes.offset, track.pes_bootstrap, program.epoch});
    }
    if (completed)
      complete(program, pid, track, offset + 188);
  }
}

size_t TransportIndex::visit_ranges(uint64_t begin, uint64_t end_offset, void *context,
                                    void (*emit)(void *, const KirinoDVRRange &)) const {
  auto eligible = [&](const AccessPoint &p) {
    return p.has_bootstrap(begin, end_offset) && p.position.ts.pts90k != INT64_MAX;
  };
  auto same = [](const AccessPoint &a, const AccessPoint &b) {
    return a.position.service.value == b.position.service.value &&
           a.position.timeline_epoch == b.position.timeline_epoch;
  };
  size_t count = 0;
  for (auto first = points_.begin(); first != points_.end(); ++first) {
    if (!eligible(*first) || !first->playback_accessible())
      continue;
    if (std::any_of(points_.begin(), first, [&](const auto &p) {
          return eligible(p) && p.playback_accessible() && same(p, *first);
        }))
      continue;
    KirinoDVRRange range{first->position, first->position};
    ++range.end.ts.pts90k;
    for (auto point = std::next(first); point != points_.end(); ++point) {
      if (!eligible(*point) || !same(*point, *first))
        continue;
      if (point->playback_accessible() && point->position.ts.pts90k < range.begin.ts.pts90k)
        range.begin = point->position;
      if (point->position.ts.pts90k >= range.end.ts.pts90k) {
        range.end = point->position;
        ++range.end.ts.pts90k;
      }
    }
    if (emit)
      emit(context, range);
    ++count;
  }
  return count;
}

void HistoryIndex::copy_ranges(uint64_t begin, uint64_t end, std::span<KirinoDVRRange> out) const {
  struct Destination {
    std::span<KirinoDVRRange> out;
    size_t used = 0;
  } destination{out};

  visit_ranges(begin, end, &destination, [](void *context, const KirinoDVRRange &range) {
    auto &d = *static_cast<Destination *>(context);
    if (d.used == d.out.size())
      throw api::Error{KIRINO_INVALID_DATA};
    d.out[d.used++] = range;
  });
  if (destination.used != out.size())
    throw api::Error{KIRINO_INVALID_DATA};
}

const AccessPoint *TransportIndex::find(const KirinoDVRPosition &pos) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TS)
    return nullptr;
  for (const auto &p : points_)
    if (p.position.dvr_id == pos.dvr_id && p.position.source.value == pos.source.value &&
        p.position.service.value == pos.service.value &&
        p.position.service.source.value == pos.service.source.value &&
        p.position.timeline_epoch == pos.timeline_epoch && p.position.ts.pts90k == pos.ts.pts90k &&
        p.pes_offset == pos.ts.pes_offset)
      return &p;
  return nullptr;
}

const AccessPoint *TransportIndex::access_point(const KirinoDVRPosition &pos, uint64_t begin,
                                                uint64_t end) const {
  const AccessPoint *best = nullptr;
  if (pos.transport != KIRINO_DVR_TRANSPORT_TS)
    return nullptr;
  for (const auto &p : points_)
    if (p.playback_accessible() && p.position.service.value == pos.service.value &&
        p.position.timeline_epoch == pos.timeline_epoch && p.position.ts.pts90k <= pos.ts.pts90k &&
        p.has_bootstrap(begin, end) && (!best || p.position.ts.pts90k > best->position.ts.pts90k))
      best = &p;
  return best;
}

std::optional<uint64_t> TransportIndex::position_end(const KirinoDVRPosition &pos, uint64_t,
                                                     uint64_t) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TS)
    return {};
  auto point = find(pos);
  return point ? std::optional(point->end_offset) : std::nullopt;
}

std::optional<EntryPoint> TransportIndex::entry(const KirinoDVRPosition &pos, uint64_t begin,
                                                uint64_t end) const {
  if (pos.transport != KIRINO_DVR_TRANSPORT_TS)
    return {};
  auto rap = access_point(pos, begin, end);
  if (!rap)
    return {};
  KirinoDVRClockBinding clock{KIRINO_DVR_NORMALIZED_TS,
                              dvr_id_,
                              pos.source,
                              pos.service,
                              pos.timeline_epoch,
                              rap->bootstrap->begin,
                              rap->end_offset,
                              rap->bootstrap->pcr_offset,
                              rap->bootstrap->raw_pcr,
                              rap->bootstrap->expanded_pcr,
                              pos.ts.pts90k,
                              rap->ts_service_id,
                              KIRINO_DVR_TRANSPORT_TS,
                              {}};
  return EntryPoint{rap->position, rap->bootstrap->begin, rap->end_offset, clock};
}

bool TransportIndex::observed_from(const KirinoDVRPosition &p, uint64_t end) const {
  for (const auto &point : points_)
    if (point.position.service.value == p.service.value &&
        point.position.timeline_epoch == p.timeline_epoch &&
        point.position.ts.pts90k >= p.ts.pts90k && point.end_offset <= end)
      return true;
  return false;
}

std::optional<KirinoDVRPosition> TransportIndex::resolve(const KirinoDVRSourcePosition &proof,
                                                         bool normalized, uint64_t begin,
                                                         uint64_t end) const {
  if (proof.transport != KIRINO_DVR_TRANSPORT_TS)
    return {};
  auto offset =
      normalized ? std::optional<uint64_t>(proof.pes_offset) : resolve_raw(proof.pes_offset);
  if (!offset)
    return {};
  for (const auto &p : points_)
    if (p.pes_offset == *offset && p.raw_pts == proof.raw_pts90k &&
        p.ts_service_id == proof.ts_service_id && p.retained(begin, end))
      return p.position;
  return {};
}

uint64_t TransportIndex::boundary_end(KirinoServiceID service, uint64_t epoch, uint64_t end) const {
  for (const auto &b : boundaries_)
    if (b.service.value == service.value && b.epoch == epoch)
      end = std::min(end, b.offset);
  return end;
}

std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>>
TransportIndex::selected_edge(const KirinoDVRPlaybackSelection &selection, uint64_t begin,
                              uint64_t end) const {
  std::optional<std::pair<KirinoDVRPosition, KirinoDVRPosition>> result;
  auto include = [&](uint16_t pid, bool video) {
    const AccessPoint *first = nullptr, *last = nullptr;
    for (const auto &p : points_)
      if (p.position.service.value == selection.scope.service.value &&
          p.position.timeline_epoch == selection.scope.timeline_epoch && p.pid == pid &&
          p.video == video && p.has_bootstrap(begin, end)) {
        if (p.random_access() && (!first || p.position.ts.pts90k < first->position.ts.pts90k))
          first = &p;
        if (!last || p.position.ts.pts90k > last->position.ts.pts90k)
          last = &p;
      }
    if (!first || !last)
      return false;
    if (!result)
      result = std::pair{first->position, last->position};
    else {
      if (first->position.ts.pts90k > result->first.ts.pts90k)
        result->first = first->position;
      if (last->position.ts.pts90k < result->second.ts.pts90k)
        result->second = last->position;
    }
    return true;
  };
  if ((selection.has_video && !include(selection.video_pid, true)) ||
      (selection.has_audio && !include(selection.audio_pid, false)))
    return {};
  if (result && result->first.ts.pts90k > result->second.ts.pts90k)
    return {};
  return result;
}

uint64_t TransportIndex::playable_end(uint64_t begin, uint64_t end) const {
  uint64_t result = begin;
  for (const auto &p : points_)
    if (p.has_bootstrap(begin, end))
      result = std::max(result, p.end_offset);
  return result;
}

bool TransportIndex::history_intervals(const KirinoDVRPosition &start, uint64_t begin, uint64_t end,
                                       std::vector<KirinoTSSavedRange> &out, size_t maximum) const {
  out.clear();
  auto epoch = start.timeline_epoch;
  auto append = [&](uint64_t limit) {
    if (begin == limit)
      return true;
    if (out.size() == maximum)
      return false;
    out.push_back({source_, epoch, begin, limit, false, {}});
    begin = limit;
    return true;
  };
  for (const auto &b : boundaries_)
    if (b.service.value == start.service.value && b.offset >= begin && b.offset < end) {
      if (!append(b.offset))
        return false;
      epoch = b.epoch + 1;
    }
  return append(end);
}

std::optional<std::pair<uint64_t, size_t>> TransportIndex::raw_packet(uint64_t offset) const {
  for (const auto &s : spans_)
    if (offset >= s.normalized_begin && (offset - s.normalized_begin) % 188 == 0 &&
        (offset - s.normalized_begin) / 188 < s.count)
      return std::pair{s.raw_begin + (offset - s.normalized_begin) / 188 * s.stride, s.stride};
  return {};
}

uint64_t TransportIndex::retained_normalized(uint64_t raw_begin, uint64_t fallback) const {
  for (const auto &s : spans_) {
    auto prefix = s.raw_begin - (s.stride == 192 ? 4 : 0);
    auto skip = raw_begin > prefix
                    ? (raw_begin - prefix) / s.stride + ((raw_begin - prefix) % s.stride != 0)
                    : 0;
    if (skip < s.count)
      return s.normalized_begin + skip * 188;
  }
  return fallback;
}

std::optional<uint64_t> TransportIndex::resolve_raw(uint64_t raw) const {
  for (const auto &span : spans_)
    if (raw >= span.raw_begin && (raw - span.raw_begin) % span.stride == 0 &&
        (raw - span.raw_begin) / span.stride < span.count) {
      auto offset = span.normalized_begin + (raw - span.raw_begin) / span.stride * 188;
      if (offset >= retained_begin_)
        return offset;
    }
  return {};
}
} // namespace kirino::dvr
