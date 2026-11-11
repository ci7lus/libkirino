// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/demux.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>

namespace kirino::commercial {
struct Memory {
  std::span<const uint8_t> bytes;
  size_t at = 0;
};

// The caller keeps the memory alive until the demux is destroyed.
inline KirinoSource memory_source(Memory &memory) {
  return {&memory,
          [](void *c) {
            auto &m = *static_cast<Memory *>(c);
            return KirinoSourceInfo{true, true, true, m.bytes.size()};
          },
          [](void *c, uint8_t *out, size_t count) {
            auto &m = *static_cast<Memory *>(c);
            if (m.at >= m.bytes.size())
              return KirinoReadResult{KIRINO_END, 0, uint64_t(m.at)};
            const size_t take = std::min(count, m.bytes.size() - m.at);
            std::memcpy(out, m.bytes.data() + m.at, take);
            KirinoReadResult result{KIRINO_OK, take, uint64_t(m.at)};
            m.at += take;
            return result;
          },
          [](void *c, int64_t offset, KirinoSeekWhence whence) {
            auto &m = *static_cast<Memory *>(c);
            int64_t base = whence == KIRINO_SEEK_SET   ? 0
                           : whence == KIRINO_SEEK_CUR ? int64_t(m.at)
                                                       : int64_t(m.bytes.size());
            const int64_t target = base + offset;
            if (target < 0 || target > int64_t(m.bytes.size()))
              return KirinoSeekResult{KIRINO_INVALID_DATA, -1};
            m.at = size_t(target);
            return KirinoSeekResult{KIRINO_OK, target};
          },
          [](void *) {},
          [](void *) {},
          [](void *) {}};
}

inline int64_t near_expected(int64_t raw_us, int64_t expected_us) {
  constexpr double kPtsPeriodUs = double(int64_t(1) << 33) * 1'000'000.0 / 90000.0;
  const double cycles = std::round(double(expected_us - raw_us) / kPtsPeriodUs);
  return raw_us + std::llround(cycles * kPtsPeriodUs);
}

using WindowDemux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;

inline WindowDemux open_probe_demux(Memory &memory, uint16_t service_id) {
  auto source = memory_source(memory);
  KirinoDemuxConfig config{};
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = service_id}};
  config.max_prepare_bytes =
      std::max<uint64_t>(uint64_t(memory.bytes.size()) * 2, 16 * 1024 * 1024);
  config.max_recovery_bytes = config.max_prepare_bytes;
  KirinoDemux *raw = nullptr;
  if (kirino_demux_open(&source, &config, &raw) != KIRINO_OK)
    return {nullptr, kirino_demux_destroy};
  return {raw, kirino_demux_destroy};
}
} // namespace kirino::commercial
