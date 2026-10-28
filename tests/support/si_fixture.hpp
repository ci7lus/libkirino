// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include <algorithm>
#include <array>
#include <kirino/analysis.h>
#include <memory>
#include <span>
#include <vector>

namespace si_test {
using Bytes = std::vector<uint8_t>;

inline void u16(Bytes &b, uint16_t v) {
  b.push_back(v >> 8);
  b.push_back(v & 255);
}

inline uint32_t crc(std::span<const uint8_t> b) {
  uint32_t c = 0xffffffffu;
  for (auto v : b) {
    c ^= uint32_t(v) << 24;
    for (int i = 0; i < 8; ++i)
      c = (c & 0x80000000u) ? (c << 1) ^ 0x04c11db7u : c << 1;
  }
  return c;
}

inline void checksum(Bytes &b) {
  auto c = crc(b);
  b.push_back(c >> 24);
  b.push_back((c >> 16) & 255);
  b.push_back((c >> 8) & 255);
  b.push_back(c & 255);
}

inline Bytes section(uint8_t tid, uint16_t ext, uint8_t version, uint8_t number, uint8_t last,
                     Bytes payload) {
  Bytes b{tid, 0xb0, 0};
  u16(b, ext);
  b.insert(b.end(), {uint8_t(0xc1 | (version << 1)), number, last});
  b.insert(b.end(), payload.begin(), payload.end());
  size_t length = b.size() + 1;
  b[1] |= uint8_t(length >> 8);
  b[2] = uint8_t(length);
  checksum(b);
  return b;
}

inline Bytes pat(uint8_t version = 0) { return section(0, 42, version, 0, 0, {0, 100, 0xe1, 0}); }

inline Bytes pmt() {
  return section(2, 100, 0, 0, 0, {0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 3, 0x52, 1, 0x30});
}

inline Bytes sdt(uint8_t version = 0, Bytes name = {0x0e, 'A', 'B'}) {
  Bytes p{0, 7, 0xff, 0, 100, 0xff, 0x80, 0};
  Bytes d{0x48, uint8_t(3 + name.size()), 1, 0, uint8_t(name.size())};
  d.insert(d.end(), name.begin(), name.end());
  p[7] = uint8_t(d.size());
  p.insert(p.end(), d.begin(), d.end());
  return section(0x42, 42, version, 0, 0, p);
}

inline Bytes eit(uint8_t number = 0, uint8_t version = 0) {
  Bytes p{0, 42, 0, 7, 1, 0x4e};
  u16(p, uint16_t(1000 + number));
  p.insert(p.end(), {0x9e, 0x8b, 0x09, 0, 0, 0, 0x30, 0, 0x80, 9, 0x4d, 7, 'j', 'p', 'n', 2, 0x0e,
                     uint8_t(number ? 'F' : 'P'), 0});
  return section(0x4e, 100, version, number, 1, p);
}

inline Bytes eit_l(uint8_t number = 0, uint8_t version = 0, uint8_t last = 3) {
  auto b = eit(number, version);
  b[7] = b[12] = last;
  b.resize(b.size() - 4);
  checksum(b);
  return b;
}

inline Bytes tdt() { return {0x70, 0x70, 5, 0x9e, 0x8b, 0x09, 0, 0}; }

inline Bytes tot() {
  Bytes b{0x73, 0x70, 0x0b, 0x9e, 0x8b, 0x09, 0, 0, 0xf0, 0};
  checksum(b);
  return b;
}

inline Bytes packet(uint16_t pid, uint8_t cc, bool start, std::span<const uint8_t> payload,
                    uint8_t pointer = 0) {
  Bytes b(188, 0xff);
  b[0] = 0x47;
  b[1] = uint8_t((pid >> 8) | (start ? 0x40 : 0));
  b[2] = uint8_t(pid);
  b[3] = uint8_t(0x10 | (cc & 15));
  size_t pos = 4;
  if (start)
    b[pos++] = pointer;
  CHECK_LE(payload.size(), 188 - pos);
  std::copy(payload.begin(), payload.end(), b.begin() + pos);
  return b;
}

inline Bytes wrap(std::span<const uint8_t> ts, size_t stride) {
  Bytes out;
  for (size_t p = 0; p < ts.size(); p += 188) {
    if (stride == 192)
      out.insert(out.end(), 4, 0);
    out.insert(out.end(), ts.begin() + p, ts.begin() + p + 188);
    if (stride == 204)
      out.insert(out.end(), 16, 0);
  }
  return out;
}

struct Input {
  Bytes bytes;
  std::array<uint8_t, 8192> cc{};

  uint64_t add(uint16_t pid, const Bytes &s) {
    auto off = bytes.size() + 5;
    size_t pos = 0;
    do {
      bool first = pos == 0;
      size_t count = std::min(s.size() - pos, size_t(first ? 183 : 184));
      auto b = packet(pid, cc[pid]++, first, std::span(s).subspan(pos, count));
      bytes.insert(bytes.end(), b.begin(), b.end());
      pos += count;
    } while (pos < s.size());
    return off;
  }

  void pad() {
    while (bytes.size() < 3 * 188)
      add(0x1fff, {});
  }
};

using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Snapshot = std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>;

inline Analysis analysis(const KirinoAnalysisConfig *c = nullptr) {
  KirinoAnalysis *a = nullptr;
  CHECK_EQ(kirino_analysis_create(c, &a), KIRINO_OK);
  CHECK(a);
  return {a, kirino_analysis_destroy};
}

inline Snapshot snapshot(KirinoAnalysis *a) {
  KirinoSISnapshot *s = nullptr;
  CHECK_EQ(kirino_analysis_snapshot(a, KIRINO_SNAPSHOT_RAW, &s), KIRINO_OK);
  CHECK(s);
  return {s, kirino_si_snapshot_release};
}

inline const KirinoSISnapshotView &view(const Snapshot &s) {
  return *kirino_si_snapshot_view(s.get());
}

inline void feed(KirinoAnalysis *a, const Input &i, uint64_t off = 0) {
  CHECK_EQ(kirino_analysis_feed(a, i.bytes.data(), i.bytes.size(), off), KIRINO_OK);
}
} // namespace si_test
