// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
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
