// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <optional>
#include <span>

namespace kirino::transport {
inline std::optional<uint64_t> read_pes_pts(std::span<const uint8_t, 5> p) {
  if ((p[0] & 0xc1) != 1 || !(p[0] & 0x30) || !(p[2] & 1) || !(p[4] & 1))
    return {};
  return uint64_t((p[0] >> 1) & 7) << 30 | uint64_t(p[1]) << 22 | uint64_t(p[2] >> 1) << 15 |
         uint64_t(p[3]) << 7 | p[4] >> 1;
}
} // namespace kirino::transport
