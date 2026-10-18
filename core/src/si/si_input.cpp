// SPDX-License-Identifier: MPL-2.0
#include "catalog/catalog_internal.hpp"
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <array>
using namespace kirino::analysis;

KirinoAnalysis::KirinoAnalysis(KirinoAnalysisConfig c, KirinoAnalysis *borrowed)
    : config(c), assembler({188, 4096, 260, 16}) {
  programs_only = borrowed != nullptr;
  owns_roster = !borrowed;
  if (config.mode != KIRINO_ANALYSIS_FINITE && config.mode != KIRINO_ANALYSIS_CONTINUOUS)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  if (!config.max_bytes)
    config.max_bytes = 1024 * 1024;
  if (!config.max_sections)
    config.max_sections = 256;
  if (!config.max_events)
    config.max_events = 256;
  if (!config.max_input_bytes)
    config.max_input_bytes = 64 * 1024 * 1024;
  if (!config.max_parsed_bytes)
    config.max_parsed_bytes = 4 * 1024 * 1024;
  if (!config.max_snapshots)
    config.max_snapshots = 32;
  if (!config.max_snapshot_bytes)
    config.max_snapshot_bytes = 16 * 1024 * 1024;
  budget = std::make_shared<Budget>(config);
  for (auto pid : {0, 0x11, 0x12, 0x14})
    if ((!programs_only || pid == 0 || pid == 0x11) &&
        (assembler.subscribe(uint16_t(pid)) != kirino::broadcast::TSSectionStatus::accepted))
      throw std::bad_alloc{};
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> owner(
      nullptr, kirino_source_identity_release);
  if (config.identity) {
    kirino_source_identity_retain(config.identity);
    owner.reset(config.identity);
  } else {
    KirinoSourceIdentity *created = nullptr;
    auto status = kirino_source_identity_create(&created);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    owner.reset(created);
  }
  if (borrowed) {
    summary.observation = borrowed->summary.observation;
    roster_owner = borrowed->roster_owner;
  } else {
    auto status = kirino::next_acquisition(*owner, summary.observation);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    roster_owner = summary.observation.acquisition_epoch;
    owner->catalog->attach(roster_owner);
  }
  try {
    if (config.observe_clock && !programs_only) {
      try {
        clocks = std::make_unique<kirino::timing::ClockJournal>(*this);
      } catch (const Limit &) {
        summary.clock_mapping = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
      }
    }
  } catch (...) {
    if (owns_roster)
      owner->catalog->detach(roster_owner);
    throw;
  }
  identity = owner.release();
}

KirinoAnalysis::~KirinoAnalysis() {
  if (owns_roster)
    identity->catalog->detach(roster_owner);
  kirino_source_identity_release(identity);
}

size_t KirinoAnalysis::retained_bytes() const {
  return budget->usage().wire + framing.size() + assembler.retained_bytes();
}

size_t KirinoAnalysis::section_count() const { return catalog_sections; }

void KirinoAnalysis::enforce_limits() const {
  if (retained_bytes() > config.max_bytes || section_count() > config.max_sections)
    throw Limit{};
}

void KirinoAnalysis::pump(bool eof) {
  for (;;) {
    if (skip) {
      auto count = std::min(skip, framing.size());
      for (size_t i = 0; i < count; ++i)
        framing.pop_front();
      skip -= count;
      front_offset += count;
      if (skip)
        return;
    }
    if (framing.empty())
      return;
    if (!stride) {
      if (framing.front() != 0x47) {
        framing.pop_front();
        ++front_offset;
        continue;
      }
      for (size_t candidate : {188, 192, 204})
        if (framing.size() > 2 * candidate && framing[candidate] == 0x47 &&
            framing[2 * candidate] == 0x47) {
          stride = candidate;
          break;
        }
      if (!stride && eof && framing.size() >= 188) {
        for (size_t candidate : {188, 192, 204})
          if (framing.size() > candidate && framing[candidate] == 0x47) {
            stride = candidate;
            break;
          }
        if (!stride && framing.size() < 376)
          stride = 188;
      }
      if (!stride) {
        if (framing.size() < 409)
          return;
        framing.pop_front();
        ++front_offset;
        continue;
      }
    }
    if (framing.size() < 188)
      return;
    if (framing.front() != 0x47) {
      stride = 0;
      kirino::timing::clock_attempt(*this, [](auto &clock) { clock.discontinuity(); });
      assembler.reset();
      partial_kinds.clear();
      refresh_state();
      continue;
    }
    std::array<uint8_t, 188> packet;
    for (size_t i = 0; i < 188; ++i) {
      packet[i] = framing.front();
      framing.pop_front();
    }
    auto offset = front_offset;
    front_offset += 188;
    skip = stride - 188;
    observe(packet, offset);
  }
}

void KirinoAnalysis::observe(std::span<const uint8_t> packet, uint64_t offset) {
  if (sequence == UINT64_MAX)
    throw Limit{};
  ++sequence;
  kirino::timing::clock_attempt(*this,
                                [&](auto &clock) { clock.observe(packet, offset, sequence); });
  auto result = assembler.feed_packet(bytes(packet), offset);
  using S = kirino::broadcast::TSSectionStatus;
  if (result.status == S::capacity_exceeded)
    throw Limit{};
  if (result.status == S::malformed)
    ++invalid_sections;
  for (const auto &section : result.sections) {
    for (unsigned stage = 0;; ++stage) {
      try {
        accept(section);
        break;
      } catch (const Limit &) {
        if (config.mode == KIRINO_ANALYSIS_FINITE)
          throw;
        if (stage == 3) {
          auto id = std::to_integer<uint8_t>(section.bytes[0]);
          unsigned kind = id == 0                      ? 0
                          : id == 2                    ? 1
                          : (id == 0x42 || id == 0x46) ? 2
                          : (id == 0x4e || id == 0x4f) ? 3
                                                       : 4;
          limited_kinds |= 1u << kind;
          refresh_state();
          break;
        }
        reclaim(stage);
      }
    }
  }
  uint16_t pid = uint16_t(((packet[1] & 31) << 8) | packet[2]);
  auto fragment = assembler.partial_section(pid);
  std::optional<unsigned> kind;
  if (!fragment.empty()) {
    auto id = std::to_integer<uint8_t>(fragment[0]);
    if (pid == 0 && id == 0)
      kind = 0;
    else if (pmt_pids.contains(pid) && id == 2)
      kind = 1;
    else if (pid == 0x11 && (id == 0x42 || id == 0x46))
      kind = 2;
    else if (pid == 0x12 && (id == 0x4e || id == 0x4f))
      kind = 3;
    else if (pid == 0x14 && (id == 0x70 || id == 0x73))
      kind = 4;
    if (kind && (*kind == 1 || *kind == 3) && config.service_id && fragment.size() >= 5) {
      auto sid = uint16_t((std::to_integer<uint16_t>(fragment[3]) << 8) |
                          std::to_integer<uint16_t>(fragment[4]));
      if (sid != config.service_id)
        kind.reset();
    }
  }
  auto found = partial_kinds.find(pid);
  if (kind && (found == partial_kinds.end() || found->second != *kind)) {
    partial_kinds[pid] = *kind;
    refresh_state();
  } else if (!kind && found != partial_kinds.end()) {
    partial_kinds.erase(found);
    refresh_state();
  }
}

void KirinoAnalysis::begin_epoch(uint64_t offset, KirinoObservationID *out) {
  KirinoObservationID next{};
  auto status = kirino::next_acquisition(*identity, next);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  reset_epoch(offset, next);
  if (program_authority)
    program_authority->reset_epoch(offset, next);
  if (out)
    *out = next;
}

void KirinoAnalysis::reset_epoch(uint64_t offset, KirinoObservationID next) {
  for (auto pid : pmt_pids)
    assembler.unsubscribe(pid);
  assembler.reset();
  pmt_pids.clear();
  tables.clear();
  current_pat.reset();
  partial_kinds.clear();
  framing.clear();
  stride = skip = catalog_sections = 0;
  content_cache.reset();
  program_cache.reset();
  typed_roster_cache.reset();
  raw_roster_cache.reset();
  ++collection_revision;
  ++media_content_revision;
  ++roster_revision;
  summary = {};
  summary.observation = next;
  summary.typed_content_revision = collection_revision;
  if (config.observe_clock && !programs_only && !clocks)
    summary.clock_mapping = {KIRINO_ACQUISITION_STALE, KIRINO_ACQUISITION_REASON_LIMIT};
  kirino::timing::clock_attempt(*this, [&](auto &clock) { clock.reset(offset); });
  front_offset = next_offset = offset;
  has_offset = true;
  input_bytes = invalid_sections = sequence = clock_offset = clock_sequence = 0;
  discarded_input_bytes = evicted_sections = 0;
  limited_kinds = stale_kinds = 0;
  broadcast_time = {};
  finished = false;
  terminal = KIRINO_OK;
}

void KirinoAnalysis::reclaim(unsigned stage) {
  bool content = false, any = false;
  for (auto it = tables.begin(); it != tables.end();) {
    auto &[key, t] = *it;
    if (stage == 0) {
      if (!t.pending.empty()) {
        evicted_sections += t.pending.size();
        unsigned kind = key.id == 0                          ? 0
                        : key.id == 2                        ? 1
                        : (key.id == 0x42 || key.id == 0x46) ? 2
                        : (key.id == 0x4e || key.id == 0x4f) ? 3
                                                             : 4;
        limited_kinds |= 1u << kind;
        t.pending.clear();
        any = true;
      }
      ++it;
      continue;
    }
    bool unused = (key.id == 0 && (!current_pat || key != *current_pat)) ||
                  (key.id == 2 && !pmt_pids.contains(key.pid)) ||
                  ((key.id == 2 || key.id == 0x4e || key.id == 0x4f) && config.service_id &&
                   key.extension != config.service_id);
    if (stage == 1 && !unused) {
      ++it;
      continue;
    }
    unsigned kind = key.id == 0                          ? 0
                    : key.id == 2                        ? 1
                    : (key.id == 0x42 || key.id == 0x46) ? 2
                    : (key.id == 0x4e || key.id == 0x4f) ? 3
                                                         : 4;
    limited_kinds |= 1u << kind;
    if (!t.published.empty()) {
      stale_kinds |= 1u << kind;
      content = true;
    }
    evicted_sections += t.published.size() + t.pending.size();
    if (current_pat && key == *current_pat)
      current_pat.reset();
    it = tables.erase(it);
    any = true;
  }
  if (any)
    changed(content);
  else
    refresh_state();
}

void KirinoAnalysis::discard_input(size_t remaining) {
  // SI backpressure never blocks transport delivery. Drop the unfinished
  // observation interval and reacquire from the next sync boundary.
  kirino::timing::clock_attempt(*this, [](auto &clock) { clock.pressure(); });
  discarded_input_bytes +=
      std::min(uint64_t(remaining + framing.size()), UINT64_MAX - discarded_input_bytes);
  input_bytes += std::min(uint64_t(remaining), UINT64_MAX - input_bytes);
  next_offset += remaining;
  front_offset = next_offset;
  framing.clear();
  assembler.reset();
  partial_kinds.clear();
  stride = skip = 0;
  limited_kinds |= 31;
  refresh_state();
}
