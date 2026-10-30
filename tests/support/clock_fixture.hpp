// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "si_fixture.hpp"
#include <kirino/timing.h>

namespace clock_test {
using namespace si_test;

struct Stream : Input {
  void headers() {
    add(0, pat());
    add(0x100, pmt());
    add(0x11, sdt());
  }

  uint64_t pcr(uint64_t base, unsigned extension = 0, bool discontinuity = false,
               uint16_t pid = 0x101) {
    auto offset = bytes.size();
    Bytes packet(188, 255);
    packet[0] = 0x47;
    packet[1] = uint8_t(pid >> 8);
    packet[2] = uint8_t(pid);
    packet[3] = uint8_t(0x20 | (cc[pid] & 15));
    packet[4] = 183;
    packet[5] = uint8_t(0x10 | (discontinuity ? 0x80 : 0));
    base &= (uint64_t(1) << 33) - 1;
    packet[6] = base >> 25;
    packet[7] = base >> 17;
    packet[8] = base >> 9;
    packet[9] = base >> 1;
    packet[10] = uint8_t((base & 1) << 7) | 0x7e | uint8_t(extension >> 8);
    packet[11] = uint8_t(extension);
    bytes.insert(bytes.end(), packet.begin(), packet.end());
    return offset;
  }

  uint64_t pes(uint64_t pts, uint16_t pid = 0x101, bool bad_marker = false) {
    auto offset = bytes.size();
    Bytes packet(188, 255);
    packet[0] = 0x47;
    packet[1] = uint8_t(0x40 | (pid >> 8));
    packet[2] = uint8_t(pid);
    packet[3] = uint8_t(0x10 | (cc[pid]++ & 15));
    Bytes header{0,
                 0,
                 1,
                 0xe0,
                 0,
                 9,
                 0x80,
                 0x80,
                 5,
                 uint8_t(0x21 | ((pts >> 29) & 14)),
                 uint8_t(pts >> 22),
                 uint8_t(((pts >> 14) & 0xfe) | 1),
                 uint8_t(pts >> 7),
                 uint8_t(((pts << 1) & 0xfe) | 1),
                 0xaa};
    if (bad_marker)
      header[11] &= 0xfe;
    std::copy(header.begin(), header.end(), packet.begin() + 4);
    bytes.insert(bytes.end(), packet.begin(), packet.end());
    return offset;
  }

  std::pair<uint64_t, uint64_t> split_pes(uint64_t pts, size_t first = 8, bool gap = false,
                                          uint8_t extra = 5) {
    uint16_t pid = 0x101;
    auto offset = bytes.size();
    Bytes header{0,
                 0,
                 1,
                 0xe0,
                 uint8_t((4 + extra) >> 8),
                 uint8_t(4 + extra),
                 0x80,
                 0x80,
                 extra,
                 uint8_t(0x21 | ((pts >> 29) & 14)),
                 uint8_t(pts >> 22),
                 uint8_t(((pts >> 14) & 0xfe) | 1),
                 uint8_t(pts >> 7),
                 uint8_t(((pts << 1) & 0xfe) | 1)};
    header.resize(9 + extra, 0xff);
    header.push_back(0xaa);
    Bytes packet(188, 255);
    packet[0] = 0x47;
    packet[1] = 0x41;
    packet[2] = 1;
    packet[3] = 0x30 | (cc[pid]++ & 15);
    packet[4] = uint8_t(183 - first);
    packet[5] = 0;
    std::copy_n(header.begin(), first, packet.end() - first);
    bytes.insert(bytes.end(), packet.begin(), packet.end());
    size_t used = first;
    uint64_t pts_offset = first > 9 ? offset + 188 - first + 9 : 0;
    while (used < header.size()) {
      if (gap) {
        ++cc[pid];
        gap = false;
      }
      auto packet_offset = bytes.size();
      Bytes next(188, 255);
      next[0] = 0x47;
      next[1] = 1;
      next[2] = 1;
      next[3] = 0x10 | (cc[pid]++ & 15);
      auto count = std::min(size_t(184), header.size() - used);
      if (used <= 9 && used + count > 9)
        pts_offset = packet_offset + 4 + 9 - used;
      std::copy_n(header.begin() + used, count, next.begin() + 4);
      bytes.insert(bytes.end(), next.begin(), next.end());
      used += count;
    }
    return {offset, pts_offset};
  }

  void utc(uint8_t second = 1) {
    auto t = tot();
    t[7] = second;
    t.resize(t.size() - 4);
    checksum(t);
    add(0x14, t);
  }

  void program(uint8_t version = 0, uint8_t title = 'P', uint8_t minute = 0, uint16_t pid = 0x12,
               uint8_t last = 1) {
    for (uint8_t n : {0, 1}) {
      auto section = eit(n, version);
      section[7] = section[12] = last;
      section[19] = uint8_t((((minute + (n ? 30 : 0)) / 10) << 4) | ((minute + (n ? 30 : 0)) % 10));
      // Event start follows the six-byte EIT scope and two-byte event id.
      section[section.size() - 6] = title;
      section.resize(section.size() - 4);
      checksum(section);
      add(pid, section);
    }
  }
};

using Clock = std::unique_ptr<KirinoClockSnapshot, decltype(&kirino_clock_snapshot_release)>;

inline Clock snapshot_clock(KirinoAnalysis *a) {
  KirinoClockSnapshot *out = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(a, &out), KIRINO_OK);
  CHECK(out);
  return {out, kirino_clock_snapshot_release};
}

inline Analysis analysis_clock(KirinoAnalysisMode mode = KIRINO_ANALYSIS_CONTINUOUS) {
  KirinoAnalysisConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 100}};
  c.mode = mode;
  c.observe_clock = true;
  return analysis(&c);
}
} // namespace clock_test
