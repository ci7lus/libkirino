// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "table_parser.hpp"

namespace kirino::si {

/// A structurally and CRC-valid ARIB TOT JST_time normalized to Unix UTC.
/// TOT's clock value is JST (UTC+09:00), unlike DVB TDT/TOT UTC fields.
struct TotSnapshot final {
  std::int64_t unix_time_seconds = 0;
  std::uint16_t mjd = 0;
  std::uint8_t hour_jst = 0;
  std::uint8_t minute = 0;
  std::uint8_t second = 0;
};

/// Parse exactly one MPEG-TS TOT section (table_id 0x73).
[[nodiscard]] ParseStatus parse_tot(std::span<const std::byte> section, TotSnapshot &out) noexcept;

[[nodiscard]] ParseStatus parse_tdt(std::span<const std::byte> section, TotSnapshot &out) noexcept;

} // namespace kirino::si
