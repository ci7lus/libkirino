// SPDX-License-Identifier: MPL-2.0
#include "broadcast/bit_parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <vector>

namespace {

std::uint32_t crc(std::span<const std::byte> bytes) {
  std::uint32_t value = 0xffffffffu;
  for (const auto byte : bytes) {
    value ^= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(byte)) << 24u;
    for (int bit = 0; bit < 8; ++bit)
      value = (value & 0x80000000u) ? (value << 1u) ^ 0x04c11db7u : value << 1u;
  }
  return value;
}

void put16(std::vector<std::byte> &value, std::uint16_t number) {
  value.push_back(std::byte(number >> 8u));
  value.push_back(std::byte(number));
}

std::vector<std::byte> descriptor(std::uint8_t tag, std::initializer_list<std::uint8_t> bytes) {
  std::vector<std::byte> value{std::byte(tag), std::byte(static_cast<unsigned char>(bytes.size()))};
  for (const auto byte : bytes)
    value.push_back(std::byte(byte));
  return value;
}

void append(std::vector<std::byte> &target, std::span<const std::byte> source) {
  target.insert(target.end(), source.begin(), source.end());
}

std::vector<std::byte>
bit_section(std::uint16_t onid, std::uint8_t version, bool current, std::uint8_t section_number,
            std::uint8_t last_section, std::span<const std::byte> network_descriptors,
            std::span<const std::pair<std::uint8_t, std::vector<std::byte>>> broadcasters,
            bool broadcast_view = false) {
  std::vector<std::byte> value{std::byte{0xc4}, std::byte{0xf0}, std::byte{0}};
  put16(value, onid);
  value.push_back(std::byte(
      static_cast<unsigned char>(0xc0u | ((version & 0x1fu) << 1u) | (current ? 1u : 0u))));
  value.push_back(std::byte(section_number));
  value.push_back(std::byte(last_section));
  const auto first_length = network_descriptors.size();
  value.push_back(std::byte(static_cast<unsigned char>(0xe0u | (broadcast_view ? 0x10u : 0u) |
                                                       ((first_length >> 8u) & 0x0fu))));
  value.push_back(std::byte(static_cast<unsigned char>(first_length)));
  append(value, network_descriptors);
  for (const auto &[broadcaster_id, descriptor_loop] : broadcasters) {
    value.push_back(std::byte(broadcaster_id));
    value.push_back(
        std::byte(static_cast<unsigned char>(0xf0u | ((descriptor_loop.size() >> 8u) & 0x0fu))));
    value.push_back(std::byte(static_cast<unsigned char>(descriptor_loop.size())));
    append(value, descriptor_loop);
  }
  const auto section_length = value.size() - 3u + 4u;
  value[1] = std::byte(static_cast<unsigned char>(0xf0u | ((section_length >> 8u) & 0x0fu)));
  value[2] = std::byte(static_cast<unsigned char>(section_length));
  const auto checksum = crc(value);
  value.push_back(std::byte(checksum >> 24u));
  value.push_back(std::byte(checksum >> 16u));
  value.push_back(std::byte(checksum >> 8u));
  value.push_back(std::byte(checksum));
  return value;
}

int fail(const char *message) {
  std::cerr << message << '\n';
  return 1;
}

} // namespace

int main() {
  using namespace kirino::broadcast;
  const auto si_transmission = descriptor(0xcd, {0x01, 0x02});
  std::vector<std::byte> network_descriptors(si_transmission);
  append(network_descriptors, si_transmission);
  const auto empty_name = descriptor(0xd8, {});
  const auto service_list = descriptor(0x41, {0x00, 0x00, 0x00, 0x00, 0x01, 0x01});
  const auto terrestrial_tv =
      descriptor(0xce, {0x1f, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00, 0xaa});
  const auto terrestrial_sound = descriptor(0xce, {0x2f, 0x00, 0x02, 0x00, 0xbb});
  const auto unknown = descriptor(0xaa, {0xde, 0xad});
  std::vector<std::byte> first_broadcaster;
  for (const auto *part :
       {&empty_name, &service_list, &terrestrial_tv, &terrestrial_sound, &unknown})
    append(first_broadcaster, *part);
  std::vector<std::byte> second_broadcaster;
  const auto empty_service_list = descriptor(0x41, {});
  append(second_broadcaster, empty_service_list);
  const std::array<std::pair<std::uint8_t, std::vector<std::byte>>, 2> broadcasters{
      {{0, first_broadcaster}, {1, second_broadcaster}}};
  const auto bytes = bit_section(0, 31, true, 0, 0, network_descriptors, broadcasters, true);
  const auto parsed = parse_ts_bit_section(bytes);
  if (!parsed.valid())
    return fail("valid CRC-correct BIT section parses");
  if (parsed.section->original_network_id != 0 || parsed.section->version != 31 ||
      !parsed.section->current_next || !parsed.section->broadcast_view_propriety ||
      parsed.section->network_descriptors.size() != 2 || parsed.section->broadcasters.size() != 2)
    return fail("BIT header and ordered repeated network descriptors are "
                "retained, including zero ONID");
  const auto &first = parsed.section->broadcasters[0];
  if (first.broadcaster_id != 0 || !first.name || !first.name->raw.empty() ||
      !first.name->utf8.empty() ||
      first.name->decode_status != kirino::si::TextDecodeStatus::decoded ||
      first.services.size() != 2 || first.services[0].service_id != 0 ||
      first.services[0].service_type != 0 || first.terrestrial_broadcaster_id != 0 ||
      first.affiliation_ids.size() != 1 || first.affiliation_ids[0] != 0 ||
      first.affiliation_broadcasters.size() != 1 ||
      first.affiliation_broadcasters[0].original_network_id != 0 ||
      first.affiliation_broadcasters[0].broadcaster_id != 0 ||
      first.terrestrial_descriptors.size() != 2 ||
      first.terrestrial_descriptors[1].broadcaster_type != 2 ||
      !first.terrestrial_descriptors[1].layout_decoded ||
      first.terrestrial_descriptors[1].private_bytes.size() != 1 || first.descriptors.size() != 5 ||
      first.descriptors.back().bytes.size() != 2)
    return fail("BIT retains empty name, zero-valued typed rows, separate "
                "TV/sound data, private and unknown bytes");
  if (parsed.section->broadcasters[1].name || parsed.section->broadcasters[1].services.size() != 0)
    return fail("absent name and empty service list remain distinct");

  const auto next_table = bit_section(0x1234, 0, false, 0, 0, {}, {});
  const auto parsed_next = parse_ts_bit_section(next_table);
  if (!parsed_next.valid() || parsed_next.section->current_next)
    return fail("current_next=0 is parsed without being promoted to current authority");

  auto conflict_desc = descriptor(0xd8, {0x0e, 'A'});
  const auto second_name = descriptor(0xd8, {0x0e, 'B'});
  append(conflict_desc, second_name);
  const auto list_one = descriptor(0x41, {0x00, 0x01, 0x01});
  const auto list_two = descriptor(0x41, {0x00, 0x02, 0x01});
  append(conflict_desc, list_one);
  append(conflict_desc, list_two);
  const std::array<std::pair<std::uint8_t, std::vector<std::byte>>, 1> conflicting_rows{
      {{7, conflict_desc}}};
  const auto conflicts = parse_ts_bit_section(bit_section(7, 3, true, 0, 0, {}, conflicting_rows));
  if (!conflicts.valid() ||
      (conflicts.section->broadcasters[0].issue_flags & ts_bit_broadcaster_issue_name_conflict) ==
          0 ||
      (conflicts.section->broadcasters[0].issue_flags &
       ts_bit_broadcaster_issue_service_list_conflict) == 0 ||
      conflicts.section->broadcasters[0].descriptors.size() != 4)
    return fail("contradictory singleton descriptors remain ordered and "
                "explicitly conflicted");

  std::vector<std::byte> duplicate_singletons;
  append(duplicate_singletons, empty_name);
  append(duplicate_singletons, empty_name);
  append(duplicate_singletons, empty_service_list);
  append(duplicate_singletons, empty_service_list);
  const std::array<std::pair<std::uint8_t, std::vector<std::byte>>, 1> duplicate_rows{
      {{8, duplicate_singletons}}};
  const auto duplicates = parse_ts_bit_section(bit_section(8, 0, true, 0, 0, {}, duplicate_rows));
  if (!duplicates.valid() ||
      (duplicates.section->broadcasters[0].issue_flags & ts_bit_broadcaster_issue_name_duplicate) ==
          0 ||
      (duplicates.section->broadcasters[0].issue_flags &
       ts_bit_broadcaster_issue_service_list_duplicate) == 0)
    return fail("duplicate singleton descriptors are marked even when their "
                "bytes match");

  auto invalid_crc = bytes;
  invalid_crc.back() ^= std::byte{1};
  if (parse_ts_bit_section(invalid_crc).status != TSBITParseStatus::crc_mismatch)
    return fail("BIT rejects invalid MPEG-2 CRC");
  auto invalid_reserved = bytes;
  invalid_reserved[8] &= std::byte{0x1f};
  // Rewriting the CRC keeps this check focused on reserved-bit validation.
  invalid_reserved.resize(invalid_reserved.size() - 4u);
  const auto reserved_crc = crc(invalid_reserved);
  invalid_reserved.push_back(std::byte(reserved_crc >> 24u));
  invalid_reserved.push_back(std::byte(reserved_crc >> 16u));
  invalid_reserved.push_back(std::byte(reserved_crc >> 8u));
  invalid_reserved.push_back(std::byte(reserved_crc));
  if (parse_ts_bit_section(invalid_reserved).status != TSBITParseStatus::invalid_header)
    return fail("BIT rejects invalid reserved header bits");
  const std::array<std::byte, 1> truncated_network_descriptor{std::byte{0x01}};
  auto malformed_loop = bit_section(1, 0, true, 0, 0, truncated_network_descriptor, {});
  malformed_loop.resize(malformed_loop.size() - 4u);
  const auto malformed_crc = crc(malformed_loop);
  malformed_loop.push_back(std::byte(malformed_crc >> 24u));
  malformed_loop.push_back(std::byte(malformed_crc >> 16u));
  malformed_loop.push_back(std::byte(malformed_crc >> 8u));
  malformed_loop.push_back(std::byte(malformed_crc));
  if (parse_ts_bit_section(malformed_loop).status != TSBITParseStatus::malformed)
    return fail("BIT rejects truncated descriptor headers after CRC validation");

  TSBITParserLimits tiny;
  tiny.max_broadcasters = 1;
  if (parse_ts_bit_section(bytes, tiny).status != TSBITParseStatus::capacity_exceeded)
    return fail("BIT parser enforces broadcaster count before retaining the table");
  tiny = {};
  tiny.max_section_bytes = bytes.size() - 1u;
  if (parse_ts_bit_section(bytes, tiny).status != TSBITParseStatus::capacity_exceeded)
    return fail("valid BIT wire rejected by a tiny section limit reports "
                "capacity, not malformed length");
  tiny = {};
  tiny.max_name_decoded_bytes = 0;
  const auto decoded_limited =
      parse_ts_bit_section(bit_section(9, 0, true, 0, 0, {}, conflicting_rows), tiny);
  if (decoded_limited.status != TSBITParseStatus::capacity_exceeded)
    return fail("ARIB decoder receives the remaining decoded-name budget "
                "before allocation");
  auto oversized = bytes;
  oversized[1] = std::byte{0xff};
  oversized[2] = std::byte{0xfe};
  if (parse_ts_bit_section(oversized).status != TSBITParseStatus::invalid_length)
    return fail("BIT rejects section lengths above the extended-section maximum");

  std::cout << "TS BIT parser checks passed\n";
  return 0;
}
