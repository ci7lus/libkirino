// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "kirino/source.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

namespace fixture {
using Bytes = std::vector<uint8_t>;

inline void word(Bytes &out, unsigned n) {
  out.push_back(n >> 8);
  out.push_back(n & 255);
}

inline uint32_t crc(const Bytes &bytes) {
  uint32_t result = 0xffffffff;
  for (auto byte : bytes) {
    result ^= static_cast<uint32_t>(byte) << 24;
    for (int bit = 0; bit < 8; ++bit)
      result = (result << 1) ^ ((result & 0x80000000) ? 0x04c11db7 : 0);
  }
  return result;
}

inline Bytes section(uint8_t table, uint16_t extension, uint8_t version, Bytes body) {
  Bytes result{table,
               0xb0,
               0,
               static_cast<uint8_t>(extension >> 8),
               static_cast<uint8_t>(extension),
               static_cast<uint8_t>(0xc1 | ((version & 31) << 1)),
               0,
               0};
  result.insert(result.end(), body.begin(), body.end());
  auto length = result.size() - 3 + 4;
  result[1] |= (length >> 8) & 15;
  result[2] = length & 255;
  auto checksum = crc(result);
  for (int n = 24; n >= 0; n -= 8)
    result.push_back(checksum >> n);
  return result;
}

inline Bytes pat() {
  Bytes body;
  word(body, 200);
  word(body, 0xe000 | 0x1100);
  word(body, 100);
  word(body, 0xe000 | 0x1000);
  return section(0, 1, 0, body);
}

inline Bytes pmt(uint16_t service, unsigned video, unsigned audio, uint8_t version) {
  Bytes body;
  word(body, 0xe000 | video);
  word(body, 0xf000);
  body.push_back(0x02);
  word(body, 0xe000 | video);
  word(body, 0xf000);
  body.push_back(0x0f);
  word(body, 0xe000 | audio);
  word(body, 0xf000);
  return section(2, service, version, body);
}

struct Component {
  uint8_t type;
  uint16_t pid;
  Bytes descriptors;
};

inline Bytes pmt_tracks(uint16_t service, uint16_t pcr, uint8_t version,
                        const std::vector<Component> &tracks) {
  Bytes body;
  word(body, 0xe000 | pcr);
  word(body, 0xf000);
  for (const auto &track : tracks) {
    body.push_back(track.type);
    word(body, 0xe000 | track.pid);
    word(body, 0xf000 | track.descriptors.size());
    body.insert(body.end(), track.descriptors.begin(), track.descriptors.end());
  }
  return section(2, service, version, body);
}

inline Bytes baseline() {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/mpeg2-mono.ts",
                     std::ios::binary);
  CHECK(file.good());
  Bytes bytes{std::istreambuf_iterator<char>(file), {}};
  CHECK_EQ(bytes.size() % 188, 0);
  CHECK_GT(bytes.size(), 188 * 20);
  return bytes;
}

// PSI syntax: ARIB STD-B10 v4.8, Part 1 section 6.1, figures 6-1/6-2.
// Payloads below come only from the local synthetic C1 fixture; no broadcast data.
inline Bytes multiplex(bool change = true) {
  auto original = baseline();
  Bytes result;
  std::array<uint8_t, 8192> counters{};
  auto append = [&](Bytes packet, unsigned pid) {
    packet[1] = (packet[1] & 0xe0) | ((pid >> 8) & 31);
    packet[2] = pid & 255;
    packet[3] = (packet[3] & 0xf0) | (counters[pid]++ & 15);
    result.insert(result.end(), packet.begin(), packet.end());
  };
  auto psi = [&](unsigned pid, const Bytes &data) {
    CHECK_LE(data.size(), 183);
    Bytes packet(188, 255);
    packet[0] = 0x47;
    packet[1] = 0x40;
    packet[2] = 0;
    packet[3] = 0x10;
    packet[4] = 0;
    std::copy(data.begin(), data.end(), packet.begin() + 5);
    append(packet, pid);
  };
  for (size_t n = 0; n < original.size() / 188; ++n) {
    bool updated = change && n >= original.size() / 188 / 2;
    unsigned video = updated ? 0x300 : 0x100, audio = updated ? 0x301 : 0x101;
    if (n % 20 == 0) {
      psi(0, pat());
      psi(0x1100, pmt(200, 0x200, 0x201, updated ? 1 : 0));
      psi(0x1000, pmt(100, video, audio, updated ? 1 : 0));
    }
    Bytes packet(original.begin() + n * 188, original.begin() + (n + 1) * 188);
    unsigned pid = ((packet[1] & 31) << 8) | packet[2];
    if (pid == 0x100 || pid == 0x101) {
      append(packet, pid == 0x100 ? video : audio);
      append(packet, pid == 0x100 ? 0x200 : 0x201);
    }
  }
  return result;
}

inline Bytes wrapping(const Bytes &ts, size_t size) {
  Bytes result;
  for (size_t n = 0; n + 188 <= ts.size(); n += 188) {
    if (size == 192)
      result.insert(result.end(), 4, 0);
    result.insert(result.end(), ts.begin() + n, ts.begin() + n + 188);
    if (size == 204)
      result.insert(result.end(), 16, 0);
  }
  return result;
}

struct MemorySource {
  Bytes bytes;
  size_t position = 0;
  bool finite = true, seekable = true, fail_seek = false;
  std::atomic<bool> cancelled{false};
  std::atomic<int> references{1};
  size_t read_calls = 0, seek_calls = 0;

  explicit MemorySource(Bytes input) : bytes(std::move(input)) {}

  KirinoSource source() {
    return {this,
            [](void *c) {
              auto &s = *static_cast<MemorySource *>(c);
              return KirinoSourceInfo{s.finite, s.seekable, true, s.bytes.size()};
            },
            [](void *c, uint8_t *out, size_t capacity) {
              auto &s = *static_cast<MemorySource *>(c);
              ++s.read_calls;
              if (s.cancelled)
                return KirinoReadResult{KIRINO_CANCELLED, 0, s.position};
              auto count = std::min(capacity, s.bytes.size() - s.position);
              auto offset = s.position;
              if (!count)
                return KirinoReadResult{KIRINO_END, 0, s.position};
              std::memcpy(out, s.bytes.data() + s.position, count);
              s.position += count;
              return KirinoReadResult{KIRINO_OK, count, offset};
            },
            [](void *c, int64_t offset, KirinoSeekWhence origin) {
              auto &s = *static_cast<MemorySource *>(c);
              ++s.seek_calls;
              if (s.fail_seek)
                return KirinoSeekResult{KIRINO_IO_ERROR, int64_t(s.position)};
              if (!s.seekable)
                return KirinoSeekResult{KIRINO_UNSUPPORTED, 0};
              int64_t base = origin == KIRINO_SEEK_SET   ? 0
                             : origin == KIRINO_SEEK_CUR ? static_cast<int64_t>(s.position)
                                                         : static_cast<int64_t>(s.bytes.size());
              if (offset < -base ||
                  (offset >= 0 && static_cast<uint64_t>(offset) > s.bytes.size() - base))
                return KirinoSeekResult{KIRINO_IO_ERROR, 0};
              s.position = static_cast<size_t>(base + offset);
              return KirinoSeekResult{KIRINO_OK, static_cast<int64_t>(s.position)};
            },
            [](void *c) { static_cast<MemorySource *>(c)->cancelled = true; },
            [](void *c) { ++static_cast<MemorySource *>(c)->references; },
            [](void *c) { --static_cast<MemorySource *>(c)->references; }};
  }
};

struct OffsetSource {
  MemorySource memory;
  uint64_t origin;

  explicit OffsetSource(Bytes bytes, uint64_t start) : memory(std::move(bytes)), origin(start) {}

  KirinoSource source() {
    return {this,
            [](void *c) {
              auto &s = *static_cast<OffsetSource *>(c);
              auto f = s.memory.source();
              auto info = f.info(f.context);
              info.length += s.origin;
              return info;
            },
            [](void *c, uint8_t *out, size_t capacity) {
              auto &s = *static_cast<OffsetSource *>(c);
              auto f = s.memory.source();
              auto result = f.read(f.context, out, capacity);
              result.physical_offset += s.origin;
              return result;
            },
            [](void *c, int64_t offset, KirinoSeekWhence whence) {
              auto &s = *static_cast<OffsetSource *>(c);
              auto f = s.memory.source();
              if (whence == KIRINO_SEEK_SET) {
                if (offset < 0 || uint64_t(offset) < s.origin)
                  return KirinoSeekResult{KIRINO_UNSUPPORTED, -1};
                offset -= int64_t(s.origin);
              }
              auto result = f.seek(f.context, offset, whence);
              if (result.status == KIRINO_OK)
                result.actual_offset += int64_t(s.origin);
              return result;
            },
            [](void *c) {
              auto &s = *static_cast<OffsetSource *>(c);
              auto f = s.memory.source();
              f.cancel(f.context);
            },
            [](void *c) { ++static_cast<OffsetSource *>(c)->memory.references; },
            [](void *c) { --static_cast<OffsetSource *>(c)->memory.references; }};
  }
};
} // namespace fixture
