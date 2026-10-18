// SPDX-License-Identifier: MPL-2.0
#include "input/input_internal.hpp"
#include "si_internal.hpp"
#include <algorithm>
#include <array>
using namespace kirino::analysis;

KirinoAnalysis::KirinoAnalysis(KirinoAnalysisConfig c)
    : config(c), assembler({188, 4096, 260, 16}) {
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
    if (assembler.subscribe(uint16_t(pid)) != kirino::broadcast::TSSectionStatus::accepted)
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
  auto status = kirino::next_acquisition(*owner, summary.observation);
  if (status != KIRINO_OK)
    throw kirino::api::Error{status};
  identity = owner.release();
}

KirinoAnalysis::~KirinoAnalysis() { kirino_source_identity_release(identity); }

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
  auto result = assembler.feed_packet(bytes(packet), offset);
  using S = kirino::broadcast::TSSectionStatus;
  if (result.status == S::capacity_exceeded)
    throw Limit{};
  if (result.status == S::malformed)
    ++invalid_sections;
  for (const auto &section : result.sections)
    accept(section);
  uint16_t pid = uint16_t(((packet[1] & 31) << 8) | packet[2]);
  auto fragment = assembler.partial_section(pid);
  std::optional<unsigned> kind;
  if (!fragment.empty()) {
    auto id = std::to_integer<uint8_t>(fragment[0]);
    if (pid == 0 && id == 0)
      kind = 0;
    else if (pmt_pids.contains(pid) && id == 2)
      kind = 1;
    else if (pid == 0x11 && id == 0x42)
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
