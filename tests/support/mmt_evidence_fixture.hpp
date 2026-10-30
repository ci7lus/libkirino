// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt_fixture.hpp"

namespace mmt_evidence_fixture {
inline std::vector<uint8_t> compressed(uint16_t cid, uint8_t mode,
                                       const std::vector<uint8_t> &payload, uint8_t address = 1) {
  std::vector<uint8_t> bytes{uint8_t(cid >> 4), uint8_t(cid << 4), mode};
  if (mode == 0x20) {
    std::vector<uint8_t> header(20);
    header[0] = 0x45;
    header[7] = 17;
    header[8] = address;
    header[12] = 239;
    header[16] = 0x12;
    header[17] = 0x34;
    header[18] = 0x56;
    header[19] = 0x78;
    bytes.insert(bytes.end(), header.begin(), header.end());
  } else if (mode == 0x60) {
    std::vector<uint8_t> header(42);
    header[0] = 0x60;
    header[4] = 17;
    header[6] = address;
    header[22] = 0xff;
    header[38] = 0x12;
    header[39] = 0x34;
    header[40] = 0x56;
    header[41] = 0x78;
    bytes.insert(bytes.end(), header.begin(), header.end());
  } else if (mode == 0x21)
    bytes.insert(bytes.end(), {0, 1});
  bytes.insert(bytes.end(), payload.begin(), payload.end());
  return mmt_fixture::tlv(3, bytes);
}

inline std::vector<uint8_t> ntp_packet(uint8_t timestamp) {
  std::vector<uint8_t> ip(96);
  ip[0] = 0x60;
  ip[5] = 56;
  ip[6] = 17;
  ip[8] = 1;
  ip[24] = 0xff;
  ip[41] = ip[43] = 123;
  ip[45] = 56;
  ip[48] = 0x24;
  ip[88] = timestamp;
  return mmt_fixture::tlv(2, ip);
}
} // namespace mmt_evidence_fixture
