// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <vector>

namespace kirino::mmt {
struct MpuTimestamp {
  uint32_t sequence = 0;
  uint64_t ntp = 0;
  bool operator==(const MpuTimestamp &) const = default;
};

struct MpuExtendedTimestamp {
  uint32_t sequence = 0;
  uint8_t pts_offset_type = 0, leap_indicator = 0;
  uint16_t decoding_time_offset = 0;
  std::vector<uint16_t> dts_pts_offsets, pts_offsets;
  bool uniform_pts_offsets = true;
  bool operator==(const MpuExtendedTimestamp &) const = default;
};

struct MpuDeclaration {
  uint32_t timescale = 0;
  MpuTimestamp timestamp;
  MpuExtendedTimestamp extended;
  bool operator==(const MpuDeclaration &) const = default;
};
} // namespace kirino::mmt
