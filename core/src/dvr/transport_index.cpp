// SPDX-License-Identifier: MPL-2.0
#include "transport_index.hpp"
#include "analysis/budget.hpp"
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include "limits.hpp"
#include "si/detail/time_table.hpp"
#include <algorithm>

namespace kirino::dvr {
namespace {
bool same_packet_except_pcr(std::span<const uint8_t> packet,
                            const std::array<uint8_t, 188> &previous) {
  // H.222.0 2.4.3.3 permits a new PCR value in an otherwise identical duplicate.
  if ((packet[3] & 0x20) && packet[4] >= 7 && (packet[5] & 0x10))
    return std::equal(packet.begin(), packet.begin() + 6, previous.begin()) &&
           std::equal(packet.begin() + 12, packet.end(), previous.begin() + 12);
  return std::equal(packet.begin(), packet.end(), previous.begin());
}

bool same_pmt_contents(const ProgramTableReceipt &previous, const analysis::Table &next) {
  if (previous.parts.size() != next.published.size())
    return false;
  for (const auto &[number, section] : next.published) {
    auto part = previous.parts.find(number);
    if (part == previous.parts.end())
      return false;
    const auto &a = part->second.parsed->raw;
    const auto &b = section.raw();
    // The SI parser has validated the CRC. Ignore it and the five version bits.
    if (a.size() != b.size() || a.size() < 12 || !std::equal(a.begin(), a.begin() + 5, b.begin()) ||
        ((a[5] ^ b[5]) & std::byte{0xc1}) != std::byte{} ||
        !std::equal(a.begin() + 6, a.end() - 4, b.begin() + 6))
      return false;
  }
  return true;
}

bool continues_pmt_timeline(const ProgramTableReceipt &previous, const analysis::Table &next) {
  if (!previous.complete(0))
    return false;
  std::optional<uint16_t> pcr;
  std::map<uint16_t, uint8_t> old_streams, new_streams;
  auto collect = [&](const broadcast::ProgramMapSection &section, auto &streams) {
    if (pcr && *pcr != section.pcr_pid)
      return false;
    pcr = section.pcr_pid;
    for (const auto &component : section.components) {
      auto [it, inserted] = streams.emplace(component.elementary_pid, component.stream_type);
      if (!inserted && it->second != component.stream_type)
        return false;
    }
    return true;
  };
  for (const auto &[number, part] : previous.parts) {
    (void)number;
    if (!collect(std::get<broadcast::ProgramMapSection>(part.parsed->parsed), old_streams))
      return false;
  }
  for (const auto &[number, section] : next.published) {
    (void)number;
    if (!collect(std::get<broadcast::ProgramMapSection>(section.data->parsed), new_streams))
      return false;
  }
  bool continuing_media = false;
  for (auto [pid, type] : new_streams) {
    auto old = old_streams.find(pid);
    if (old == old_streams.end())
      continue;
    if (old->second != type)
      return false;
    continuing_media |= type == 0x02 || type == 0x1b || type == 0x0f;
  }
  return continuing_media;
}
} // namespace

KirinoDVRPosition TransportIndex::position(const AccessPoint &point) const {
  KirinoDVRPosition result{};
  result.dvr_id = dvr_id_;
  result.source = source_;
  result.service = {source_, point.service};
  result.timeline_epoch = point.epoch;
  result.index_revision = point.revision;
  result.transport = KIRINO_DVR_TRANSPORT_TS;
  result.timescale = 90000;
  result.ts = {point.pts, point.pes_offset};
  return result;
}

size_t TransportIndex::resident_bytes() const {
  return metadata_->storage() + analysis_->ts()->budget->usage().storage +
         (origin_budget_ ? origin_budget_->usage().storage : 0);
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
    : limits_(resolve_limits(limits)), dvr_id_(id), source_(kirino_source_identity_id(identity)),
      parent_(std::move(budget)), metadata_(std::make_shared<Budget>(size_t(limits.max_index_bytes),
                                                                     KIRINO_DVR_RESOURCE_INDEX)) {
  if (!limits.max_index_bytes || !limits_.max_index_entries || !limits.max_snapshot_bytes)
    throw api::Error{KIRINO_INVALID_DATA};
  allocation_ = parent_->reserve(size_t(limits.max_index_bytes), LeaseKind::reservation,
                                 AllocationDomain::history);
  auto analysis_limit = std::min(size_t(limits.max_index_bytes / 2), size_t(65536));
  if (analysis_limit < 1024)
    throw api::Error{KIRINO_LIMIT};
  analysis_allocation_ = metadata_->reserve(analysis_limit, LeaseKind::reservation);
  control_allocation_ =
      reserve_metadata(sizeof(KirinoAnalysis) + sizeof(analysis::TSState) + sizeof(TransportIndex));
  KirinoAnalysisConfig config{};
  config.identity = identity;
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.max_bytes = analysis_limit / 2;
  config.max_parsed_bytes = analysis_limit / 2;
  config.max_snapshot_bytes = analysis_limit;
  config.max_sections = std::min(uint64_t(256), limits_.max_index_entries);
  analysis_ = std::make_unique<KirinoAnalysis>(config);
  try {
    const auto limit = std::min(size_t(limits.max_index_bytes / 4), size_t(262144));
    origin_allocation_ = metadata_->reserve(limit, LeaseKind::reservation);
    KirinoAnalysisConfig origin_config{};
    origin_config.max_bytes = limit;
    origin_config.max_parsed_bytes = limit;
    origin_config.max_snapshot_bytes = limit;
    origin_config.max_sections = limits_.max_index_entries;
    origin_config.max_snapshots = limits_.max_index_entries;
    origin_config.max_retained_bytes = limit;
    origin_budget_ = std::make_shared<analysis::Budget>(origin_config);
    origin_tot_ = std::make_unique<broadcast::TSSectionExtractor>(
        broadcast::TSSectionLimits{188, 4096, 1, 1});
    origin_tot_allocation_ = std::make_unique<analysis::Reservation>(
        origin_budget_, analysis::Usage{0, 0,
                                        sizeof(broadcast::TSSectionExtractor) +
                                            origin_tot_->maximum_pid_storage() + 8192,
                                        0});
    if (origin_tot_->subscribe(0x14) != broadcast::TSSectionStatus::accepted)
      origin_tot_.reset();
  } catch (const ResourceError &) {
    drop_origins();
  } catch (const analysis::Limit &) {
    drop_origins();
  } catch (const std::bad_alloc &) {
    drop_origins();
  }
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
      p.lease = reserve_metadata(sizeof(Program) + 128);
      p.pmt_pid = pid;
      p.service = analysis_->ts()->identity->catalog->service(analysis_->ts()->roster_owner,
                                                              {key.extension, service});
      auto previous = std::find_if(boundaries_.rbegin(), boundaries_.rend(), [&](const auto &b) {
        return b.service.value == p.service.value;
      });
      if (previous != boundaries_.rend()) {
        p.epoch = previous->next_epoch;
        p.epoch_start = previous->offset;
      } else {
        p.epoch = allocate_epoch();
      }
      if (!initial_pat_seen_ && head_continuous_ && origin_budget_) {
        try {
          p.origin = std::make_unique<HistoryRecordingOrigin>(
              analysis_->ts()->summary.observation, p.service,
              KirinoServiceTransportView{KIRINO_TRANSPORT_TS, {.ts = {key.extension, service}}},
              origin_budget_);
        } catch (const analysis::Limit &) {
          p.origin.reset();
        } catch (const std::bad_alloc &) {
          p.origin.reset();
        }
      }
      programs_.emplace(service, std::move(p));
    }
    initial_pat_seen_ = true;
  } else if (key.id == 2) {
    auto it = programs_.find(key.extension);
    if (it == programs_.end() || it->second.pmt_pid != key.pid)
      return;
    auto &program = it->second;
    if (!program.pmt.parts.empty() && program.pmt.version != table.published_version &&
        !same_pmt_contents(program.pmt, table) && !continues_pmt_timeline(program.pmt, table))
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
    if (program.origin) {
      try {
        std::vector<HistoryOriginComponent> components;
        for (auto [pid, type] : streams) {
          if (type != 1 && type != 2 && type != 0x1b && type != 0x24 && type != 3 && type != 4 &&
              type != 0x0f && type != 0x11)
            continue;
          auto track = analysis_->ts()->identity->catalog->track(
              analysis_->ts()->roster_owner, {{pat_.key->extension, key.extension}, pid, type});
          components.push_back({pid, type, track.id});
        }
        program.origin->configure(program.pcr_pid, components);
      } catch (const analysis::Limit &) {
        program.origin.reset();
      } catch (const std::bad_alloc &) {
        program.origin.reset();
      }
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
        program.tracks.emplace(pid, std::make_unique<Track>(type, reserve_metadata(sizeof(Track))));
      }
  }
}

void TransportIndex::drop_origins() noexcept {
  for (auto &[sid, p] : programs_) {
    (void)sid;
    p.origin.reset();
  }
  for (auto &b : boundaries_)
    b.origin.reset();
  origin_tot_.reset();
  origin_tot_allocation_.reset();
  origin_budget_.reset();
  origin_allocation_.reset();
}

std::shared_ptr<Lease> TransportIndex::reserve_metadata(size_t bytes) {
  try {
    return metadata_->reserve(bytes);
  } catch (const ResourceError &) {
    if (!origin_allocation_)
      throw;
    drop_origins();
    return metadata_->reserve(bytes);
  }
}

uint64_t TransportIndex::allocate_epoch() {
  if (last_epoch_ == UINT64_MAX)
    throw api::Error{KIRINO_LIMIT};
  return ++last_epoch_;
}

void TransportIndex::boundary(Program &p) {
  if (boundaries_.size() >= limits_.max_index_entries)
    throw ResourceError(KIRINO_DVR_RESOURCE_INDEX, KIRINO_DVR_UNIT_COUNT, 1, boundaries_.size(),
                        limits_.max_index_entries);
  auto next_epoch = allocate_epoch();
  boundaries_.push_back({p.service,
                         p.epoch,
                         next_epoch,
                         current_offset_,
                         {},
                         reserve_metadata(sizeof(Boundary) + 64)});
  boundaries_.back().origin = std::move(p.origin);
  if (boundaries_.back().origin)
    boundaries_.back().origin->boundary();
  p.epoch = next_epoch;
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
  head_continuous_ = false;
  if (origin_tot_)
    origin_tot_->reset();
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
      return p.service == program.service.value && p.epoch == program.epoch && p.pid == pid &&
             p.random_access();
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
  auto charge = reserve_metadata(sizeof(AccessPoint) + index_point_overhead);
  points_.push_back(
      {program.service.value, program.epoch, ++revision_, *pts, pes.offset, end, *pes.pts,
       bootstrap, std::move(charge), uint16_t(0), pid, track.type == 2 || track.type == 0x1b,
       std::any_of(program.tracks.begin(), program.tracks.end(), [](const auto &entry) {
         return entry.second->type == 2 || entry.second->type == 0x1b;
       })});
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
  if (!observed_packet_) {
    observed_packet_ = true;
    if (raw != 0 && !(stride == 192 && raw == 4))
      head_continuous_ = false;
  }
  current_offset_ = offset;
  trim(retained_begin);
  if (!spans_.empty() && spans_.back().stride == stride &&
      spans_.back().raw_begin + spans_.back().count * stride == raw)
    ++spans_.back().count;
  else {
    if (spans_.size() >= limits_.max_index_entries)
      throw api::Error{KIRINO_LIMIT};
    spans_.push_back({raw, offset, 1, stride, reserve_metadata(sizeof(RawSpan) + 64)});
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
    if (program.origin) {
      try {
        program.origin->packet(packet, offset,
                               program.pcr_offset == offset
                                   ? std::optional<int64_t>(program.expanded_pcr)
                                   : std::nullopt);
      } catch (const analysis::Limit &) {
        program.origin.reset();
      } catch (const std::bad_alloc &) {
        program.origin.reset();
      }
    }
    auto found = program.tracks.find(pid);
    if (found == program.tracks.end() || !has_payload || at >= 188)
      continue;
    auto &track = *found->second;
    auto cc = uint8_t(packet[3] & 15);
    if (track.cc && cc == *track.cc && track.has_previous &&
        same_packet_except_pcr(packet, track.previous))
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
  if (origin_tot_ && pid == 0x14) {
    try {
      auto result = origin_tot_->feed_packet(std::as_bytes(packet), offset);
      for (const auto &section : result.sections) {
        si::TotSnapshot tot;
        if (section.gap_before || si::parse_tot(section.bytes, tot) != si::ParseStatus::ok)
          continue;
        for (auto &[sid, p] : programs_) {
          (void)sid;
          if (!p.origin)
            continue;
          try {
            p.origin->utc(tot.unix_time_seconds, section.source_offset);
          } catch (const analysis::Limit &) {
            p.origin.reset();
          } catch (const std::bad_alloc &) {
            p.origin.reset();
          }
        }
      }
    } catch (const std::bad_alloc &) {
      drop_origins();
    } catch (const analysis::Limit &) {
      drop_origins();
    }
  }
}

KirinoRecordingOrigin *TransportIndex::recording_origin(KirinoServiceID service, uint64_t epoch) {
  if (service.source.value != source_.value || !epoch)
    return nullptr;
  try {
    for (auto &[sid, p] : programs_) {
      (void)sid;
      if (p.service.value == service.value && p.epoch == epoch)
        return p.origin ? p.origin->publication() : nullptr;
    }
    for (auto &b : boundaries_)
      if (b.service.value == service.value && b.epoch == epoch)
        return b.origin ? b.origin->publication() : nullptr;
  } catch (const analysis::Limit &) {
  } catch (const std::bad_alloc &) {
  }
  return nullptr;
}

size_t TransportIndex::visit_ranges(uint64_t begin, uint64_t end_offset, void *context,
                                    void (*emit)(void *, const KirinoDVRRange &)) const {
  auto eligible = [&](const AccessPoint &p) {
    return p.has_bootstrap(begin, end_offset) && p.pts != INT64_MAX;
  };
  auto same = [](const AccessPoint &a, const AccessPoint &b) {
    return a.service == b.service && a.epoch == b.epoch;
  };
  size_t count = 0;
  for (auto first = points_.begin(); first != points_.end(); ++first) {
    if (!eligible(*first) || !first->playback_accessible())
      continue;
    if (std::any_of(points_.begin(), first, [&](const auto &p) {
          return eligible(p) && p.playback_accessible() && same(p, *first);
        }))
      continue;
    KirinoDVRRange range{position(*first), position(*first)};
    ++range.end.ts.pts90k;
    for (auto point = std::next(first); point != points_.end(); ++point) {
      if (!eligible(*point) || !same(*point, *first))
        continue;
      if (point->playback_accessible() && point->pts < range.begin.ts.pts90k)
        range.begin = position(*point);
      if (point->pts >= range.end.ts.pts90k) {
        range.end = position(*point);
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
  if (pos.transport != KIRINO_DVR_TRANSPORT_TS || pos.dvr_id != dvr_id_ ||
      pos.source.value != source_.value || pos.service.source.value != source_.value)
    return nullptr;
  for (const auto &p : points_)
    if (p.service == pos.service.value && p.epoch == pos.timeline_epoch && p.pts == pos.ts.pts90k &&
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
    if (p.playback_accessible() && p.service == pos.service.value &&
        p.epoch == pos.timeline_epoch && p.pts <= pos.ts.pts90k && p.has_bootstrap(begin, end) &&
        (!best || p.pts > best->pts))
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
  return EntryPoint{position(*rap), rap->bootstrap->begin, rap->end_offset, clock};
}

bool TransportIndex::observed_from(const KirinoDVRPosition &p, uint64_t end) const {
  for (const auto &point : points_)
    if (point.service == p.service.value && point.epoch == p.timeline_epoch &&
        point.pts >= p.ts.pts90k && point.end_offset <= end)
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
      return position(p);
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
      if (p.service == selection.scope.service.value && p.epoch == selection.scope.timeline_epoch &&
          p.pid == pid && p.video == video && p.has_bootstrap(begin, end)) {
        if (p.random_access() && (!first || p.pts < first->pts))
          first = &p;
        if (!last || p.pts > last->pts)
          last = &p;
      }
    if (!first || !last)
      return false;
    if (!result)
      result = std::pair{position(*first), position(*last)};
    else {
      if (first->pts > result->first.ts.pts90k)
        result->first = position(*first);
      if (last->pts < result->second.ts.pts90k)
        result->second = position(*last);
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
      epoch = b.next_epoch;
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
