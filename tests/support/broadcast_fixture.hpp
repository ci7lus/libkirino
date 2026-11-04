// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "si_fixture.hpp"
#include <kirino/broadcast.h>

namespace broadcast_test {
using namespace si_test;
using Broadcast = std::unique_ptr<KirinoBroadcast, decltype(&kirino_broadcast_release)>;
using Snapshot =
    std::unique_ptr<KirinoBroadcastSnapshot, decltype(&kirino_broadcast_snapshot_release)>;

inline Broadcast collector(const KirinoBroadcastLimits *limits = nullptr) {
  KirinoBroadcast *p = nullptr;
  CHECK_EQ(kirino_broadcast_create(limits, &p), KIRINO_OK);
  return {p, kirino_broadcast_release};
}

inline KirinoBroadcastSummary query(KirinoBroadcast *p) {
  KirinoBroadcastSummary q{};
  CHECK_EQ(kirino_broadcast_query(p, &q), KIRINO_OK);
  return q;
}

inline Snapshot snapshot(KirinoBroadcast *p) {
  KirinoBroadcastSnapshot *s = nullptr;
  CHECK_EQ(kirino_broadcast_snapshot(p, 0, &s), KIRINO_OK);
  return {s, kirino_broadcast_snapshot_release};
}

inline Bytes bit(uint16_t onid = 7, uint8_t version = 0, uint8_t number = 0, uint8_t last = 0) {
  auto b = section(0xc4, onid, version, number, last,
                   {0xe0, 0, 1, 0xf0, 8, 0xd8, 0, 0xce, 4, 0x2f, 0, 2, 0});
  b[1] |= 0x40;
  b.resize(b.size() - 4);
  checksum(b);
  return b;
}

inline Bytes data_pmt(uint8_t version = 0, uint8_t number = 0, uint8_t last = 0, uint8_t tag = 0x40,
                      uint16_t pid = 0x150) {
  Bytes payload{0xe1,
                1,
                0xf0,
                0,
                0x0d,
                uint8_t(0xe0 | (pid >> 8)),
                uint8_t(pid),
                0xf0,
                10,
                0x52,
                1,
                tag,
                0xfd,
                5,
                0,
                7,
                0x1f,
                0xf8,
                0};
  return section(2, 100, version, number, last, payload);
}

inline Bytes data_pmt_info(Bytes additional, uint8_t version = 0, Bytes program = {}) {
  Bytes descriptors{0x52, 1, 0x40, 0xfd, uint8_t(2 + additional.size()), 0, 7};
  descriptors.insert(descriptors.end(), additional.begin(), additional.end());
  descriptors.insert(descriptors.end(), {0xc7, 9, 0, 0x0b, 0x77, 0, 0, 'j', 'p', 'n', 0});
  Bytes payload{0xe1, 1, uint8_t(0xf0 | (program.size() >> 8)), uint8_t(program.size())};
  payload.insert(payload.end(), program.begin(), program.end());
  payload.insert(payload.end(), {0x0d, 0xe1, 0x50, uint8_t(0xf0 | (descriptors.size() >> 8)),
                                 uint8_t(descriptors.size())});
  payload.insert(payload.end(), descriptors.begin(), descriptors.end());
  return section(2, 100, version, 0, 0, payload);
}

inline void attach(KirinoAnalysis *a, KirinoBroadcast *b,
                   uint32_t mask = KIRINO_BROADCAST_CATALOG) {
  KirinoBroadcastRequest r{};
  r.mask = mask;
  CHECK_EQ(kirino_analysis_set_broadcast(a, b, &r), KIRINO_OK);
}

inline void process(KirinoBroadcast *b) {
  CHECK_EQ(kirino_broadcast_process(b, 256, nullptr), KIRINO_OK);
}
} // namespace broadcast_test
