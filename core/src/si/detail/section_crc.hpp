// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace kirino::broadcast {
inline bool section_crc_valid(std::span<const std::byte> bytes) noexcept {
  uint32_t crc = 0xffffffffu;
  for (auto byte : bytes) {
    crc ^= uint32_t(std::to_integer<uint8_t>(byte)) << 24u;
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = crc & 0x80000000u ? (crc << 1u) ^ 0x04c11db7u : crc << 1u;
  }
  return crc == 0;
}
} // namespace kirino::broadcast
