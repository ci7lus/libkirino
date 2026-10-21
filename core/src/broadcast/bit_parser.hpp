// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "si/detail/table_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kirino::broadcast {

enum class TSBITParseStatus : std::uint8_t {
  accepted,
  unsupported_table,
  truncated,
  invalid_length,
  invalid_header,
  crc_mismatch,
  malformed,
  capacity_exceeded,
  out_of_memory
};

enum class TSBITDescriptorLoop : std::uint8_t { network, broadcaster };

struct TSBITDescriptorObservation {
  TSBITDescriptorLoop loop = TSBITDescriptorLoop::network;
  std::uint16_t ordinal = 0;
  std::uint8_t tag = 0;
  std::vector<std::byte> bytes;
};

struct TSBITServiceEntry {
  std::uint8_t service_type = 0;
  std::uint16_t service_id = 0;
};

struct TSBITAffiliationBroadcaster {
  std::uint16_t original_network_id = 0;
  std::uint8_t broadcaster_id = 0;
};

/// One ordered 0xce occurrence. Type 1 and type 2 retain their own typed
/// fields; unknown types retain their type and full raw descriptor in the
/// parallel descriptor list without being reinterpreted as terrestrial TV.
struct TSBITTerrestrialDescriptor {
  std::uint16_t descriptor_ordinal = 0;
  std::uint8_t broadcaster_type = 0;
  bool layout_decoded = false;
  std::optional<std::uint16_t> terrestrial_broadcaster_id;
  std::vector<std::uint8_t> affiliation_ids;
  std::vector<TSBITAffiliationBroadcaster> affiliation_broadcasters;
  std::vector<std::byte> private_bytes;
};

enum TSBITBroadcasterIssue : std::uint32_t {
  ts_bit_broadcaster_issue_none = 0,
  ts_bit_broadcaster_issue_name_conflict = 1u << 0,
  ts_bit_broadcaster_issue_service_list_conflict = 1u << 1,
  ts_bit_broadcaster_issue_terrestrial_id_conflict = 1u << 2,
  ts_bit_broadcaster_issue_text_decode = 1u << 3,
  ts_bit_broadcaster_issue_descriptor_malformed = 1u << 4,
  ts_bit_broadcaster_issue_name_duplicate = 1u << 5,
  ts_bit_broadcaster_issue_service_list_duplicate = 1u << 6
};

struct TSBITBroadcaster {
  std::uint8_t broadcaster_id = 0;
  /// Absent 0xd8 and a present, zero-byte 0xd8 remain distinct.
  std::optional<si::AribString> name;
  std::vector<TSBITServiceEntry> services;
  /// These arrays project type-1 terrestrial-broadcaster descriptors only.
  /// The occurrence-specific values for both supported types are retained
  /// in terrestrial_descriptors, in source order.
  std::vector<std::uint8_t> affiliation_ids;
  std::vector<TSBITAffiliationBroadcaster> affiliation_broadcasters;
  std::optional<std::uint16_t> terrestrial_broadcaster_id;
  std::vector<TSBITTerrestrialDescriptor> terrestrial_descriptors;
  std::vector<TSBITDescriptorObservation> descriptors;
  std::uint32_t issue_flags = ts_bit_broadcaster_issue_none;
};

struct TSBITParsedSection {
  std::uint16_t original_network_id = 0;
  std::uint8_t table_id = 0xc4;
  std::uint8_t version = 0;
  bool current_next = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::optional<std::uint64_t> source_offset;
  bool broadcast_view_propriety = false;
  std::vector<TSBITDescriptorObservation> network_descriptors;
  std::vector<TSBITBroadcaster> broadcasters;
  std::vector<std::byte> raw_section;
};

struct TSBITParserLimits {
  std::size_t max_section_bytes = 4096;
  std::size_t max_descriptors = 2048;
  std::size_t max_descriptor_payload_bytes = 64u * 1024u;
  std::size_t max_unknown_descriptor_bytes = 16u * 1024u;
  std::size_t max_broadcasters = 512;
  std::size_t max_items = 2048;
  std::size_t max_name_raw_bytes = 4096;
  std::size_t max_name_decoded_bytes = 16u * 1024u;
};

struct TSBITParseResult {
  TSBITParseStatus status = TSBITParseStatus::malformed;
  std::optional<TSBITParsedSection> section;

  [[nodiscard]] bool valid() const noexcept {
    return status == TSBITParseStatus::accepted && section.has_value();
  }
};

/// Parses one complete PID 0x0024/table 0xc4 BIT section. It validates the
/// extended-section envelope and CRC before retaining any descriptor values.
[[nodiscard]] TSBITParseResult parse_ts_bit_section(std::span<const std::byte> section,
                                                    TSBITParserLimits limits = {}) noexcept;

} // namespace kirino::broadcast
