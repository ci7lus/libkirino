// SPDX-License-Identifier: MPL-2.0
#include "detail/time_table.hpp"

namespace kirino::si {
namespace {

std::uint8_t u8(std::byte value) noexcept { return std::to_integer<std::uint8_t>(value); }

bool bcd(std::uint8_t value, std::uint8_t &out) noexcept {
  const auto high = static_cast<std::uint8_t>(value >> 4u);
  const auto low = static_cast<std::uint8_t>(value & 0x0fu);
  if (high > 9 || low > 9)
    return false;
  out = static_cast<std::uint8_t>(high * 10u + low);
  return true;
}

std::uint32_t crc_mpeg2(std::span<const std::byte> bytes) noexcept {
  std::uint32_t crc = 0xffffffffu;
  for (const auto byte : bytes) {
    crc ^= static_cast<std::uint32_t>(u8(byte)) << 24u;
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x80000000u) != 0 ? (crc << 1u) ^ 0x04c11db7u : crc << 1u;
    }
  }
  return crc;
}

ParseStatus parse_clock(std::span<const std::byte> section, TotSnapshot &out) noexcept {
  const auto mjd = static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(section[3])) << 8u) |
                                              u8(section[4]));
  std::uint8_t hour = 0, minute = 0, second = 0;
  if (!bcd(u8(section[5]), hour) || !bcd(u8(section[6]), minute) || !bcd(u8(section[7]), second) ||
      hour > 23u || minute > 59u || second > 59u)
    return ParseStatus::malformed;

  constexpr std::int64_t kUnixMjd = 40587;
  constexpr std::int64_t kSecondsPerDay = 86400;
  const auto days = static_cast<std::int64_t>(mjd) - kUnixMjd;
  const auto day_seconds =
      static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + second;
  const auto jst_seconds = days * kSecondsPerDay + day_seconds;
  out = {jst_seconds - 9 * 3600, mjd, hour, minute, second};
  return ParseStatus::ok;
}

} // namespace

ParseStatus parse_tot(std::span<const std::byte> section, TotSnapshot &out) noexcept {
  if (section.size() < 3)
    return ParseStatus::truncated;
  if (u8(section[0]) != 0x73u)
    return ParseStatus::invalid_table;

  const auto length_field = static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(u8(section[1]) & 0x0fu) << 8u) | u8(section[2]));
  if ((u8(section[1]) & 0xf0u) != 0x70u || length_field < 11u || length_field > 1021u)
    return ParseStatus::invalid_section_length;
  const auto total = static_cast<std::size_t>(length_field) + 3u;
  if (section.size() < total)
    return ParseStatus::truncated;
  if (section.size() != total)
    return ParseStatus::invalid_section_length;
  if (crc_mpeg2(section) != 0)
    return ParseStatus::crc_mismatch;

  const auto descriptor_field = static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(u8(section[8]) & 0x0fu) << 8u) | u8(section[9]));
  if ((u8(section[8]) & 0xf0u) != 0xf0u)
    return ParseStatus::malformed;
  const auto descriptor_length = static_cast<std::size_t>(descriptor_field);
  if (descriptor_length != static_cast<std::size_t>(length_field) - 11u)
    return ParseStatus::invalid_section_length;
  const auto descriptor_end = 10u + descriptor_length;
  const auto crc_start = total - 4u;
  if (descriptor_end != crc_start)
    return ParseStatus::invalid_section_length;
  for (auto offset = 10u; offset < descriptor_end;) {
    if (descriptor_end - offset < 2u)
      return ParseStatus::malformed;
    const auto descriptor_size = static_cast<std::size_t>(u8(section[offset + 1u]));
    offset += 2u;
    if (descriptor_size > descriptor_end - offset)
      return ParseStatus::malformed;
    offset += descriptor_size;
  }

  return parse_clock(section, out);
}

ParseStatus parse_tdt(std::span<const std::byte> section, TotSnapshot &out) noexcept {
  if (section.size() < 3)
    return ParseStatus::truncated;
  if (u8(section[0]) != 0x70u)
    return ParseStatus::invalid_table;
  if (u8(section[1]) != 0x70u || u8(section[2]) != 5u)
    return ParseStatus::invalid_section_length;
  if (section.size() < 8u)
    return ParseStatus::truncated;
  if (section.size() != 8u)
    return ParseStatus::invalid_section_length;
  return parse_clock(section, out);
}

} // namespace kirino::si
