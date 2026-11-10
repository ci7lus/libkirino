// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "hevc_initialization_fixture.hpp"
#include "mmt_evidence_fixture.hpp"
#include <span>
#include <vector>

namespace mmt_live_fixture {
// One MPU: compressed-IP full header and MPT (with this MPU's timestamp),
// then an HEVC random access unit split over MFUs. Each MPU repeats the
// complete bootstrap a new parser needs.
inline std::vector<uint8_t> valid_wire(uint32_t mpu = 1, uint64_t anchor = uint64_t(100) << 32,
                                       uint32_t first_sequence = 1, bool trigger = true,
                                       std::span<const uint8_t> bytes = hevc_fixture::main) {
  using Bytes = std::vector<uint8_t>;
  Bytes wire = mmt_evidence_fixture::compressed(
      1, 0x60,
      mmt_fixture::signalling_mmtp(mpu, 0, mmt_fixture::video_discovery_message(mpu, anchor)));
  const auto add = [&](uint32_t sequence, bool rap, const Bytes &payload) {
    const auto packet = mmt_fixture::tlv_for_mmtp(
        1, mmt_fixture::mmtp_packet(0xf300, sequence, 100U << 16, rap,
                                    mmt_fixture::mpu_payload(mpu, payload)));
    wire.insert(wire.end(), packet.begin(), packet.end());
  };
  uint32_t sequence = first_sequence;
  add(sequence++, true, {0, 0, 0, 2, 0x46, 1});
  size_t start = 0;
  while (start < bytes.size()) {
    const auto prefix = bytes[start + 2] == 1 ? 3u : 4u;
    const auto begin = start + prefix;
    size_t end = begin;
    while (end + 3 < bytes.size() &&
           !(bytes[end] == 0 && bytes[end + 1] == 0 &&
             (bytes[end + 2] == 1 || (bytes[end + 2] == 0 && bytes[end + 3] == 1))))
      ++end;
    if (end + 3 >= bytes.size())
      end = bytes.size();
    Bytes mfu;
    mmt_fixture::append_u32(mfu, uint32_t(end - begin));
    mfu.insert(mfu.end(), bytes.begin() + begin, bytes.begin() + end);
    start = end;
    add(sequence++, false, mfu);
  }
  if (trigger)
    add(sequence, false, {0, 0, 0, 2, 0x46, 1});
  for (unsigned i = 0; i < 8; ++i)
    input_test::pad_tlv(wire);
  return wire;
}

// A continuous live stream of count one-second MPUs, each padded to 1024 bytes.
inline std::vector<uint8_t> live_wire(uint32_t count, uint32_t first = 1) {
  std::vector<uint8_t> wire;
  for (uint32_t mpu = first; mpu < first + count; ++mpu) {
    auto part = valid_wire(mpu, uint64_t(99 + mpu) << 32, 1 + (mpu - 1) * 5, false);
    input_test::append(part,
                       input_test::tlv(0xff, std::vector<uint8_t>(1024 - part.size() - 4, 0xff)));
    wire.insert(wire.end(), part.begin(), part.end());
  }
  return wire;
}
} // namespace mmt_live_fixture
