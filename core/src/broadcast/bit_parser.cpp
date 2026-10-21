// SPDX-License-Identifier: MPL-2.0
#include "broadcast/bit_parser.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace kirino::broadcast {
namespace {

std::uint8_t u8(std::byte value) noexcept { return std::to_integer<std::uint8_t>(value); }

std::uint16_t u16(const std::byte *value) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(value[0])) << 8u) |
                                    static_cast<std::uint16_t>(u8(value[1])));
}

std::uint32_t mpeg2_crc(std::span<const std::byte> bytes) noexcept {
  std::uint32_t value = 0xffffffffu;
  for (const auto byte : bytes) {
    value ^= static_cast<std::uint32_t>(u8(byte)) << 24u;
    for (int bit = 0; bit < 8; ++bit)
      value = (value & 0x80000000u) ? (value << 1u) ^ 0x04c11db7u : value << 1u;
  }
  return value;
}

bool checked_add(std::size_t lhs, std::size_t rhs, std::size_t &out) noexcept {
  if (rhs > std::numeric_limits<std::size_t>::max() - lhs)
    return false;
  out = lhs + rhs;
  return true;
}

struct ParseBudget {
  std::size_t descriptors = 0;
  std::size_t descriptor_bytes = 0;
  std::size_t unknown_descriptor_bytes = 0;
  std::size_t items = 0;
  std::size_t raw_name_bytes = 0;
  std::size_t decoded_name_bytes = 0;
};

bool reserve_charge(std::size_t amount, std::size_t limit, std::size_t &used) noexcept {
  std::size_t next = 0;
  if (!checked_add(used, amount, next) || next > limit)
    return false;
  used = next;
  return true;
}

TSBITParseStatus parse_terrestrial_descriptor(std::span<const std::byte> bytes,
                                              std::uint16_t ordinal, TSBITBroadcaster &broadcaster,
                                              ParseBudget &budget,
                                              const TSBITParserLimits &limits) {
  if (bytes.empty())
    return TSBITParseStatus::malformed;
  TSBITTerrestrialDescriptor descriptor;
  descriptor.descriptor_ordinal = ordinal;
  descriptor.broadcaster_type = static_cast<std::uint8_t>(u8(bytes[0]) >> 4u);
  const auto type = descriptor.broadcaster_type;
  if ((u8(bytes[0]) & 0x0fu) != 0x0fu)
    return TSBITParseStatus::malformed;
  if (type != 1u && type != 2u) {
    broadcaster.terrestrial_descriptors.push_back(std::move(descriptor));
    return TSBITParseStatus::accepted;
  }
  // Both defined B-10 branches share the fixed prefix and item loops. Keep
  // type 2 typed as sound metadata, but never merge it into the type-1 wire
  // projection used for terrestrialBroadcasterId.
  if (bytes.size() < 4u)
    return TSBITParseStatus::malformed;
  descriptor.terrestrial_broadcaster_id = u16(bytes.data() + 1);
  const auto affiliation_count = static_cast<std::size_t>(u8(bytes[3]) >> 4u);
  const auto referred_count = static_cast<std::size_t>(u8(bytes[3]) & 0x0fu);
  std::size_t referred_bytes = 0;
  if (referred_count > std::numeric_limits<std::size_t>::max() / 3u)
    return TSBITParseStatus::capacity_exceeded;
  referred_bytes = referred_count * 3u;
  std::size_t loop_bytes = 0;
  if (!checked_add(affiliation_count, referred_bytes, loop_bytes) || loop_bytes > bytes.size() - 4u)
    return TSBITParseStatus::malformed;
  std::size_t new_items = 0;
  if (!checked_add(affiliation_count, referred_count, new_items) ||
      !reserve_charge(new_items, limits.max_items, budget.items))
    return TSBITParseStatus::capacity_exceeded;
  descriptor.affiliation_ids.reserve(affiliation_count);
  std::size_t pos = 4;
  for (std::size_t index = 0; index < affiliation_count; ++index)
    descriptor.affiliation_ids.push_back(u8(bytes[pos++]));
  descriptor.affiliation_broadcasters.reserve(referred_count);
  for (std::size_t index = 0; index < referred_count; ++index) {
    descriptor.affiliation_broadcasters.push_back(
        {.original_network_id = u16(bytes.data() + pos), .broadcaster_id = u8(bytes[pos + 2])});
    pos += 3;
  }
  descriptor.private_bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());
  descriptor.layout_decoded = true;
  if (type == 1u) {
    const auto terrestrial_id = descriptor.terrestrial_broadcaster_id;
    if (broadcaster.terrestrial_broadcaster_id &&
        *broadcaster.terrestrial_broadcaster_id != *terrestrial_id) {
      broadcaster.terrestrial_broadcaster_id.reset();
      broadcaster.issue_flags |= ts_bit_broadcaster_issue_terrestrial_id_conflict;
    } else if ((broadcaster.issue_flags & ts_bit_broadcaster_issue_terrestrial_id_conflict) == 0) {
      broadcaster.terrestrial_broadcaster_id = terrestrial_id;
    }
    broadcaster.affiliation_ids.insert(broadcaster.affiliation_ids.end(),
                                       descriptor.affiliation_ids.begin(),
                                       descriptor.affiliation_ids.end());
    broadcaster.affiliation_broadcasters.insert(broadcaster.affiliation_broadcasters.end(),
                                                descriptor.affiliation_broadcasters.begin(),
                                                descriptor.affiliation_broadcasters.end());
  }
  broadcaster.terrestrial_descriptors.push_back(std::move(descriptor));
  return TSBITParseStatus::accepted;
}

TSBITParseStatus parse_descriptor_loop(std::span<const std::byte> bytes, TSBITDescriptorLoop loop,
                                       std::vector<TSBITDescriptorObservation> &observations,
                                       TSBITBroadcaster *broadcaster, ParseBudget &budget,
                                       const TSBITParserLimits &limits) {
  std::optional<std::vector<std::byte>> first_name;
  std::optional<std::vector<std::byte>> first_services;
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    if (bytes.size() - pos < 2u)
      return TSBITParseStatus::malformed;
    const auto tag = u8(bytes[pos]);
    const auto length = static_cast<std::size_t>(u8(bytes[pos + 1]));
    pos += 2u;
    if (length > bytes.size() - pos)
      return TSBITParseStatus::malformed;
    if (!reserve_charge(1u, limits.max_descriptors, budget.descriptors) ||
        !reserve_charge(length, limits.max_descriptor_payload_bytes, budget.descriptor_bytes))
      return TSBITParseStatus::capacity_exceeded;
    const auto payload = bytes.subspan(pos, length);
    const bool unknown_ce = tag == 0xceu && (payload.empty() || (u8(payload.front()) >> 4u) > 2u ||
                                             (u8(payload.front()) >> 4u) == 0u);
    if ((loop == TSBITDescriptorLoop::network) || (tag != 0xd8u && tag != 0x41u && tag != 0xceu) ||
        unknown_ce) {
      if (!reserve_charge(length, limits.max_unknown_descriptor_bytes,
                          budget.unknown_descriptor_bytes))
        return TSBITParseStatus::capacity_exceeded;
    }
    if (observations.size() >= std::numeric_limits<std::uint16_t>::max())
      return TSBITParseStatus::capacity_exceeded;
    TSBITDescriptorObservation raw;
    raw.loop = loop;
    raw.ordinal = static_cast<std::uint16_t>(observations.size());
    raw.tag = tag;
    raw.bytes.assign(payload.begin(), payload.end());
    const auto ordinal = raw.ordinal;
    observations.push_back(std::move(raw));

    if (broadcaster && tag == 0xd8u) {
      if (!first_name) {
        if (!reserve_charge(length, limits.max_name_raw_bytes, budget.raw_name_bytes))
          return TSBITParseStatus::capacity_exceeded;
        const auto remaining_decoded =
            limits.max_name_decoded_bytes -
            std::min(budget.decoded_name_bytes, limits.max_name_decoded_bytes);
        auto decoded = si::decode_arib(payload, remaining_decoded);
        if (decoded.decode_status == si::TextDecodeStatus::capacity_exceeded)
          return TSBITParseStatus::capacity_exceeded;
        if (decoded.utf8.size() > limits.max_name_decoded_bytes ||
            !reserve_charge(decoded.utf8.size(), limits.max_name_decoded_bytes,
                            budget.decoded_name_bytes))
          return TSBITParseStatus::capacity_exceeded;
        if (decoded.decode_status != si::TextDecodeStatus::decoded &&
            decoded.decode_status != si::TextDecodeStatus::decoded_with_fallback)
          broadcaster->issue_flags |= ts_bit_broadcaster_issue_text_decode;
        first_name = std::vector<std::byte>(payload.begin(), payload.end());
        broadcaster->name = std::move(decoded);
      } else if (*first_name == std::vector<std::byte>(payload.begin(), payload.end())) {
        broadcaster->issue_flags |= ts_bit_broadcaster_issue_name_duplicate;
      } else {
        broadcaster->issue_flags |= ts_bit_broadcaster_issue_name_conflict;
      }
    } else if (broadcaster && tag == 0x41u) {
      if ((length % 3u) != 0u)
        return TSBITParseStatus::malformed;
      if (!first_services) {
        const auto count = length / 3u;
        if (!reserve_charge(count, limits.max_items, budget.items))
          return TSBITParseStatus::capacity_exceeded;
        first_services = std::vector<std::byte>(payload.begin(), payload.end());
        broadcaster->services.reserve(count);
        for (std::size_t offset = 0; offset < length; offset += 3u) {
          broadcaster->services.push_back({.service_type = u8(payload[offset + 2]),
                                           .service_id = u16(payload.data() + offset)});
        }
      } else if (*first_services == std::vector<std::byte>(payload.begin(), payload.end())) {
        broadcaster->issue_flags |= ts_bit_broadcaster_issue_service_list_duplicate;
      } else {
        broadcaster->issue_flags |= ts_bit_broadcaster_issue_service_list_conflict;
      }
    } else if (broadcaster && tag == 0xceu) {
      const auto status =
          parse_terrestrial_descriptor(payload, ordinal, *broadcaster, budget, limits);
      if (status != TSBITParseStatus::accepted)
        return status;
    }
    pos += length;
  }
  return pos == bytes.size() ? TSBITParseStatus::accepted : TSBITParseStatus::malformed;
}

} // namespace

TSBITParseResult parse_ts_bit_section(std::span<const std::byte> bytes,
                                      TSBITParserLimits limits) noexcept {
  try {
    if (bytes.size() < 3u)
      return {TSBITParseStatus::truncated, std::nullopt};
    if (u8(bytes[0]) != 0xc4u)
      return {TSBITParseStatus::unsupported_table, std::nullopt};
    const auto section_length = static_cast<std::size_t>(
        (static_cast<std::size_t>(u8(bytes[1]) & 0x0fu) << 8u) | u8(bytes[2]));
    if (section_length < 11u || section_length > 4093u || section_length + 3u > 4096u)
      return {TSBITParseStatus::invalid_length, std::nullopt};
    if (section_length + 3u > limits.max_section_bytes)
      return {TSBITParseStatus::capacity_exceeded, std::nullopt};
    if (section_length + 3u != bytes.size())
      return {bytes.size() < section_length + 3u ? TSBITParseStatus::truncated
                                                 : TSBITParseStatus::invalid_length,
              std::nullopt};
    // BIT is an extended private section. Its syntax, private, and
    // reserved bits are fixed, as are the reserved fields in its header
    // and descriptor-loop lengths.
    if ((u8(bytes[1]) & 0xf0u) != 0xf0u || (u8(bytes[5]) & 0xc0u) != 0xc0u ||
        (u8(bytes[8]) & 0xe0u) != 0xe0u)
      return {TSBITParseStatus::invalid_header, std::nullopt};
    if (mpeg2_crc(bytes) != 0u)
      return {TSBITParseStatus::crc_mismatch, std::nullopt};

    TSBITParsedSection parsed;
    parsed.original_network_id = u16(bytes.data() + 3);
    parsed.version = static_cast<std::uint8_t>((u8(bytes[5]) >> 1u) & 0x1fu);
    parsed.current_next = (u8(bytes[5]) & 0x01u) != 0;
    parsed.section_number = u8(bytes[6]);
    parsed.last_section_number = u8(bytes[7]);
    parsed.broadcast_view_propriety = (u8(bytes[8]) & 0x10u) != 0;
    if (parsed.section_number > parsed.last_section_number)
      return {TSBITParseStatus::malformed, std::nullopt};
    const auto first_loop_length = static_cast<std::size_t>(
        (static_cast<std::size_t>(u8(bytes[8]) & 0x0fu) << 8u) | u8(bytes[9]));
    const auto end = bytes.size() - 4u;
    if (first_loop_length > end - 10u)
      return {TSBITParseStatus::malformed, std::nullopt};
    ParseBudget budget;
    auto status =
        parse_descriptor_loop(bytes.subspan(10u, first_loop_length), TSBITDescriptorLoop::network,
                              parsed.network_descriptors, nullptr, budget, limits);
    if (status != TSBITParseStatus::accepted)
      return {status, std::nullopt};

    std::size_t pos = 10u + first_loop_length;
    while (pos < end) {
      if (end - pos < 3u)
        return {TSBITParseStatus::malformed, std::nullopt};
      if ((u8(bytes[pos + 1u]) & 0xf0u) != 0xf0u)
        return {TSBITParseStatus::invalid_header, std::nullopt};
      const auto descriptor_length = static_cast<std::size_t>(
          (static_cast<std::size_t>(u8(bytes[pos + 1u]) & 0x0fu) << 8u) | u8(bytes[pos + 2u]));
      pos += 3u;
      if (descriptor_length > end - pos)
        return {TSBITParseStatus::malformed, std::nullopt};
      if (parsed.broadcasters.size() >= limits.max_broadcasters)
        return {TSBITParseStatus::capacity_exceeded, std::nullopt};
      TSBITBroadcaster broadcaster;
      broadcaster.broadcaster_id = u8(bytes[pos - 3u]);
      status = parse_descriptor_loop(bytes.subspan(pos, descriptor_length),
                                     TSBITDescriptorLoop::broadcaster, broadcaster.descriptors,
                                     &broadcaster, budget, limits);
      if (status != TSBITParseStatus::accepted)
        return {status, std::nullopt};
      parsed.broadcasters.push_back(std::move(broadcaster));
      pos += descriptor_length;
    }
    if (pos != end)
      return {TSBITParseStatus::malformed, std::nullopt};
    parsed.raw_section.assign(bytes.begin(), bytes.end());
    return {TSBITParseStatus::accepted, std::move(parsed)};
  } catch (const std::bad_alloc &) {
    return {TSBITParseStatus::out_of_memory, std::nullopt};
  } catch (...) {
    return {TSBITParseStatus::malformed, std::nullopt};
  }
}

} // namespace kirino::broadcast
