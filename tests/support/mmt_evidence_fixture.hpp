// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "input_probe_fixture.hpp"
#include "mmt_fixture.hpp"

namespace mmt_evidence_fixture {
inline std::vector<uint8_t> ordinary(bool v6, const std::vector<uint8_t> &payload,
                                     uint16_t source_port = 0x1234, uint8_t address = 1) {
  auto ip = v6 ? input_test::ipv6(payload) : input_test::ipv4(payload);
  const size_t header = v6 ? 40 : 20, source = v6 ? 8 : 12, width = v6 ? 16 : 4;
  std::fill_n(ip.begin() + source, width * 2, 0);
  ip[source] = address;
  ip[source + width] = v6 ? 0xff : 239;
  ip[header] = uint8_t(source_port >> 8);
  ip[header + 1] = uint8_t(source_port);
  ip[header + 2] = 0x56;
  ip[header + 3] = 0x78;
  input_test::seal_udp_checksums(ip);
  return input_test::tlv(v6 ? 2 : 1, ip);
}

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
  input_test::seal_udp_checksums(ip);
  return mmt_fixture::tlv(2, ip);
}
} // namespace mmt_evidence_fixture
