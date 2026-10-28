// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "clock_fixture.hpp"
#include "kirino/dvr.h"
#include <array>
#include <cstdint>
#include <vector>

namespace dvr_test {
using Bytes = std::vector<uint8_t>;

inline std::array<uint8_t, 188> packet(uint16_t pid, uint8_t value) {
  std::array<uint8_t, 188> p;
  p.fill(value);
  p[0] = 0x47;
  p[1] = uint8_t(pid >> 8) & 31;
  p[2] = uint8_t(pid);
  p[3] = 0x10 | (value & 15);
  return p;
}

inline Bytes transport(size_t stride, size_t count = 12) {
  Bytes result;
  for (size_t n = 0; n < count; ++n) {
    if (stride == 192)
      result.insert(result.end(), {0, 0, 0, uint8_t(n)});
    auto p = packet(uint16_t(100 + n % 3), uint8_t(n));
    result.insert(result.end(), p.begin(), p.end());
    if (stride == 204)
      result.insert(result.end(), 16, 0);
  }
  return result;
}
} // namespace dvr_test

namespace dvr_test {
struct Stream : clock_test::Stream {
  void headers(uint8_t version = 0, uint8_t video_type = 0x02) {
    add(0, si_test::pat());
    auto table = si_test::pmt();
    table[5] = uint8_t(0xc1 | (version << 1));
    table[12] = video_type;
    table.resize(table.size() - 4);
    si_test::checksum(table);
    add(0x100, table);
  }

  uint64_t pes(uint64_t pts, const Bytes &payload, uint16_t pid = 0x101, bool unbounded = false) {
    auto start = bytes.size();
    auto size = 8 + payload.size();
    Bytes data{0,
               0,
               1,
               uint8_t(pid == 0x101 ? 0xe0 : 0xc0),
               uint8_t(unbounded ? 0 : size >> 8),
               uint8_t(unbounded ? 0 : size),
               0x80,
               0x80,
               5,
               uint8_t(0x21 | ((pts >> 29) & 14)),
               uint8_t(pts >> 22),
               uint8_t(((pts >> 14) & 0xfe) | 1),
               uint8_t(pts >> 7),
               uint8_t(((pts << 1) & 0xfe) | 1)};
    data.insert(data.end(), payload.begin(), payload.end());
    size_t used = 0;
    while (used < data.size()) {
      auto count = std::min(size_t(184), data.size() - used);
      Bytes p(188, 0xff);
      p[0] = 0x47;
      p[1] = uint8_t((pid >> 8) | (!used ? 0x40 : 0));
      p[2] = uint8_t(pid);
      p[3] = uint8_t((count == 184 ? 0x10 : 0x30) | (cc[pid]++ & 15));
      auto at = 4u;
      if (count < 184) {
        p[4] = uint8_t(183 - count);
        if (p[4])
          p[5] = 0;
        at = unsigned(188 - count);
      }
      std::copy_n(data.begin() + used, count, p.begin() + at);
      bytes.insert(bytes.end(), p.begin(), p.end());
      used += count;
    }
    return start;
  }
};

inline Bytes mpeg2(bool closed = true) {
  return {0,    0,    1, 0xb3, 0x2d, 0x01, 0xe0, 0x33, 0xff, 0xff,
          0xe0, 0x18, 0, 0,    1,    0xb5, 0x14, 0x8a, 0,    1,
          0,    0,    0, 0,    1,    0xb8, 0,    8,    0,    uint8_t(closed ? 0x40 : 0),
          0,    0,    1, 0,    0,    0x0f, 0xff, 0xf8, 0,    0,
          1,    0xb7};
}
} // namespace dvr_test

namespace dvr_test {
inline Bytes stereo_adts(size_t size = 1024, bool crc = false) {
  Bytes frame(size, 0x55);
  frame[0] = 0xff;
  frame[1] = crc ? 0xf0 : 0xf1;
  frame[2] = 0x4c;
  frame[3] = uint8_t(0x80 | ((size >> 11) & 3));
  frame[4] = uint8_t(size >> 3);
  frame[5] = uint8_t(((size & 7) << 5) | 0x1f);
  frame[6] = 0xfc;
  if (crc) {
    frame[7] = 0;
    frame[8] = 0;
  }
  return frame;
}

inline Bytes pce_adts() {
  Bytes bits;
  auto put = [&](unsigned value, unsigned count) {
    while (count--)
      bits.push_back(uint8_t((value >> count) & 1));
  };
  put(5, 3);
  put(0, 4);
  put(1, 2);
  put(3, 4);
  put(2, 4);
  put(0, 4);
  put(0, 4);
  put(0, 2);
  put(0, 3);
  put(0, 4);
  put(0, 1);
  put(0, 1);
  put(0, 1);
  put(0, 1);
  put(0, 4);
  put(0, 1);
  put(1, 4);
  while (bits.size() % 8)
    put(0, 1);
  put(0, 8);
  put(7, 3);
  while (bits.size() % 8)
    put(0, 1);
  Bytes payload(bits.size() / 8);
  for (size_t n = 0; n < bits.size(); ++n)
    payload[n / 8] |= bits[n] << (7 - n % 8);
  auto size = payload.size() + 7;
  Bytes frame{0xff,
              0xf1,
              0x4c,
              uint8_t((size >> 11) & 3),
              uint8_t(size >> 3),
              uint8_t(((size & 7) << 5) | 0x1f),
              0xfc};
  frame.insert(frame.end(), payload.begin(), payload.end());
  return frame;
}
} // namespace dvr_test

namespace dvr_test {
inline KirinoStatus enter_window(KirinoDVR *d, const KirinoDVRPosition *position,
                                 KirinoDVRWindowResult *out, KirinoDVRFailureDetail *detail) {
  KirinoDVRFailureDetail local{};
  if (!detail)
    detail = &local;
  KirinoDVRPreparedEntry *entry = nullptr;
  auto status = kirino_dvr_entry_prepare(d, position, &entry, detail);
  if (status != KIRINO_OK) {
    *out = {};
    out->reason = detail->has_reason ? detail->reason : KIRINO_DVR_POSITION_UNAVAILABLE;
    return detail->has_reason ? KIRINO_OK : status;
  }
  KirinoDVREntryResult result{};
  status = kirino_dvr_entry_commit(entry, &result, detail);
  kirino_dvr_entry_release(entry);
  if (status == KIRINO_OK)
    *out = result.window;
  kirino_dvr_reader_release(result.reader);
  kirino_dvr_snapshot_release(result.snapshot);
  return status;
}
} // namespace dvr_test
