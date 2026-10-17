// SPDX-License-Identifier: MPL-2.0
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
  for (auto pid : {0, 0x11, 0x12, 0x14})
    if (assembler.subscribe(uint16_t(pid)) != kirino::broadcast::TSSectionStatus::accepted)
      throw std::bad_alloc{};
}

size_t KirinoAnalysis::retained_bytes() const {
  size_t count = framing.size() + assembler.retained_bytes();
  for (const auto &[key, t] : tables) {
    (void)key;
    for (const auto *entries : {&t.published, &t.pending})
      for (const auto &[n, s] : *entries) {
        (void)n;
        count += s.raw.size();
      }
  }
  return count;
}

size_t KirinoAnalysis::section_count() const {
  size_t count = 0;
  for (const auto &[key, t] : tables) {
    (void)key;
    count += t.published.size() + t.pending.size();
  }
  return count;
}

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
  auto result = assembler.feed_packet(bytes(packet), offset);
  using S = kirino::broadcast::TSSectionStatus;
  if (result.status == S::capacity_exceeded)
    throw Limit{};
  if (result.status == S::malformed)
    ++invalid_sections;
  for (const auto &section : result.sections)
    accept(section);
}
