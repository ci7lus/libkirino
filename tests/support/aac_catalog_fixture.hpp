// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "ts_fixture.hpp"

namespace aac_fixture {
using fixture::Bytes;

struct Bits {
  Bytes bytes;
  unsigned bit = 0;

  void put(unsigned value, unsigned width) {
    for (unsigned i = 0; i < width; ++i, ++bit) {
      if (!(bit & 7))
        bytes.push_back(0);
      bytes.back() |= ((value >> (width - i - 1)) & 1) << (7 - (bit & 7));
    }
  }

  void align() {
    while (bit & 7)
      put(0, 1);
  }
};

inline Bytes adts(Bytes payload, unsigned config = 0, unsigned frequency = 4, bool crc = false) {
  auto size = payload.size() + (crc ? 9 : 7);
  Bytes out{0xff,
            uint8_t(crc ? 0xf0 : 0xf1),
            uint8_t(0x40 | (frequency << 2) | (config >> 2)),
            uint8_t((config & 3) << 6 | (size >> 11)),
            uint8_t(size >> 3),
            uint8_t((size & 7) << 5),
            0xfc};
  if (crc)
    out.insert(out.end(), {0, 0});
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}
enum class Layout { dual, stereo, surround, duplicate };

inline Bytes pce(Layout layout = Layout::dual, bool prefix = false, bool crc = false) {
  Bits b;
  if (prefix) {
    b.put(4, 3);
    b.put(0, 4);
    b.put(1, 1);
    b.put(0, 8);
  }
  b.put(5, 3);
  b.put(0, 4);
  b.put(1, 2);
  b.put(4, 4);
  b.put(layout == Layout::stereo ? 1 : 2, 4);
  b.put(0, 4);
  b.put(layout == Layout::surround ? 1 : 0, 4);
  b.put(layout == Layout::surround ? 1 : 0, 2);
  b.put(0, 3);
  b.put(0, 4);
  b.put(0, 3);
  if (layout == Layout::stereo) {
    b.put(1, 1);
    b.put(0, 4);
  } else if (layout == Layout::surround) {
    b.put(1, 1);
    b.put(0, 4);
    b.put(0, 1);
    b.put(0, 4);
    b.put(1, 1);
    b.put(1, 4);
    b.put(0, 4);
  } else {
    b.put(0, 1);
    b.put(0, 4);
    b.put(0, 1);
    b.put(layout == Layout::duplicate ? 0 : 1, 4);
  }
  b.align();
  b.put(0, 8);
  b.put(7, 3);
  b.align();
  return adts(b.bytes, 0, 4, crc);
}

inline Bytes transport(const std::vector<Bytes> &frames, bool reincarnate = false) {
  Bytes out;
  std::array<uint8_t, 8192> cc{};
  auto packet = [&](unsigned pid, const Bytes &payload, bool psi) {
    Bytes p(188, 0xff);
    p[0] = 0x47;
    p[1] = 0x40 | (pid >> 8);
    p[2] = pid;
    p[3] = 0x30 | (cc[pid]++ & 15);
    auto length = payload.size() + (psi ? 1 : 0);
    CHECK_LE(length, 182);
    p[4] = uint8_t(183 - length);
    p[5] = 0;
    auto offset = 5 + p[4];
    if (psi)
      p[offset++] = 0;
    std::copy(payload.begin(), payload.end(), p.begin() + offset);
    out.insert(out.end(), p.begin(), p.end());
  };
  packet(0, fixture::section(0, 1, 0, {0, 100, 0xf0, 0}), true);
  packet(0x1000, fixture::pmt_tracks(100, 0x101, 0, {{0xf, 0x101, {}}}), true);
  size_t index = 0;
  for (const auto &frame : frames) {
    if (reincarnate && index == 1) {
      packet(0x1000, fixture::pmt_tracks(100, 0x102, 1, {{0xf, 0x102, {}}}), true);
    }
    if (reincarnate && index == 2) {
      packet(0x1000, fixture::pmt_tracks(100, 0x101, 2, {{0xf, 0x101, {}}}), true);
    }
    ++index;
    Bytes pes{0, 0, 1, 0xc0};
    fixture::word(pes, frame.size() * 3 + 3);
    pes.insert(pes.end(), {0x80, 0, 0});
    for (unsigned n = 0; n < 3; ++n)
      pes.insert(pes.end(), frame.begin(), frame.end());
    packet(reincarnate && index == 2 ? 0x102 : 0x101, pes, false);
  }
  while (out.size() < 10 * 188)
    packet(0x1fff, {}, false);
  return out;
}
} // namespace aac_fixture
