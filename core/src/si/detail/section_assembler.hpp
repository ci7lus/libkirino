// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "kirino/catalog.h"
#include "table_parser.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace kirino::broadcast {

enum class TSSectionStatus : std::uint8_t {
  accepted,
  incomplete,
  duplicate,
  conflict,
  stale,
  gap,
  malformed,
  unsupported,
  capacity_exceeded
};

struct TSSectionObservation {
  std::uint16_t pid = 0;
  std::uint8_t continuity_counter = 0;
  /// Physical source byte containing the first section byte.
  std::uint64_t source_offset = 0;
  /// Exclusive physical source position after the section's final byte.
  /// For a split section this is in the packet that completed its CRC.
  std::uint64_t completion_source_offset = 0;
  bool gap_before = false;
  std::vector<std::byte> bytes;
};

struct TSSectionLimits {
  std::size_t max_packet_bytes = 188;
  std::size_t max_section_bytes = 4096;
  std::size_t max_tracked_pids = 64;
  std::size_t max_sections_per_packet = 16;
};

struct TSSectionFeedResult {
  TSSectionStatus status = TSSectionStatus::incomplete;
  std::vector<TSSectionObservation> sections;
};

struct ProgramAssociationSection {
  std::uint16_t transport_stream_id = 0;
  std::uint8_t version = 0;
  bool current = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::vector<std::pair<std::uint16_t, std::uint16_t>> programs; // program number, PMT PID
};

struct ProgramAssociationSnapshot {
  std::uint16_t transport_stream_id = 0;
  std::uint8_t version = 0;
  std::uint64_t revision = 0;
  std::vector<std::pair<std::uint16_t, std::uint16_t>> programs;
};

[[nodiscard]] TSSectionStatus
parse_program_association_section(std::span<const std::byte> section,
                                  ProgramAssociationSection &out, std::size_t max_programs = 256,
                                  std::size_t max_section_bytes = 1024) noexcept;

/// Atomically publishes a complete PAT version so a partial multi-section
/// table cannot route a selected service through a stale PMT PID.
class ProgramAssociationCatalog final {
public:
  explicit ProgramAssociationCatalog(std::size_t max_programs = 256, std::size_t max_sections = 64);
  [[nodiscard]] TSSectionStatus ingest(std::span<const std::byte> section) noexcept;

  [[nodiscard]] const std::optional<ProgramAssociationSnapshot> &snapshot() const noexcept {
    return snapshot_;
  }

  void reset() noexcept;

private:
  std::size_t max_programs_;
  std::size_t max_sections_;
  std::optional<ProgramAssociationSnapshot> snapshot_;
  std::optional<std::uint8_t> pending_version_;
  std::uint16_t pending_transport_stream_id_ = 0;
  std::uint8_t pending_last_section_ = 0;
  std::vector<std::optional<ProgramAssociationSection>> pending_sections_;
  std::vector<std::optional<std::vector<std::byte>>> pending_wire_sections_;
  bool pending_conflict_ = false;
  std::vector<std::vector<std::byte>> committed_wire_sections_;
  std::uint64_t revision_ = 0;
};

/// Bounded MPEG-2 TS PSI section reassembly for explicitly subscribed PIDs.
/// The caller supplies complete 188-byte TS packets and their source byte
/// offset.
class TSSectionExtractor final {
public:
  explicit TSSectionExtractor(TSSectionLimits limits = {});
  [[nodiscard]] TSSectionStatus subscribe(std::uint16_t pid) noexcept;
  void unsubscribe(std::uint16_t pid) noexcept;
  [[nodiscard]] TSSectionFeedResult feed_packet(std::span<const std::byte> packet,
                                                std::uint64_t source_offset) noexcept;
  void reset() noexcept;

  [[nodiscard]] std::size_t maximum_pid_storage() const noexcept {
    return limits_.max_section_bytes + sizeof(PIDState) + 64;
  }

  [[nodiscard]] std::size_t retained_bytes(uint16_t pid) const noexcept {
    auto it = pids_.find(pid);
    if (it == pids_.end())
      return 0;
    return it->second.partial.size() + (it->second.has_previous_packet ? 188u : 0u);
  }

  [[nodiscard]] std::size_t retained_bytes() const noexcept { return retained_bytes_; }

  [[nodiscard]] std::span<const std::byte> partial_section(std::uint16_t pid) const noexcept {
    auto found = pids_.find(pid);
    if (found == pids_.end())
      return {};
    return found->second.partial;
  }

private:
  struct PIDState {
    std::optional<std::uint8_t> last_payload_cc;
    std::vector<std::byte> partial;
    std::optional<std::size_t> expected_size;
    std::uint64_t partial_source_offset = 0;
    bool sticky_gap = false;
    std::array<std::byte, 188> previous_packet{};
    bool has_previous_packet = false;
  };

  std::size_t retained_bytes_ = 0;
  TSSectionLimits limits_;
  std::map<std::uint16_t, PIDState> pids_;
};

struct AdditionalAribEntryPointInfo {
  bool auto_start = false;
  std::uint8_t document_resolution = 0;
  bool use_xml = false;
  bool default_version = false;
  bool independent = false;
  bool style_for_tv = false;
  std::uint16_t bml_major_version = 0;
  std::uint16_t bml_minor_version = 0;
  std::optional<std::uint16_t> bxml_major_version;
  std::optional<std::uint16_t> bxml_minor_version;
};

struct AdditionalAribCarouselInfo {
  std::uint8_t data_event_id = 0;
  bool event_section = false;
  bool on_demand_retrieval = false;
  bool file_storable = false;
  std::uint8_t start_priority = 0;
};

struct AdditionalAribBXMLInfo {
  std::uint8_t transmission_format = 0;
  bool entry_point = false;
  std::optional<AdditionalAribEntryPointInfo> entry_point_info;
  std::optional<AdditionalAribCarouselInfo> carousel_info;
  std::vector<std::byte> raw;
};

struct ProgramMapDescriptor {
  uint8_t tag = 0;
  std::vector<std::byte> payload;
};

struct ProgramMapComponent {
  std::uint16_t pmt_pid = 0;
  std::uint16_t elementary_pid = 0;
  std::optional<std::uint8_t> component_id;
  std::uint8_t stream_type = 0;
  std::optional<std::uint16_t> data_component_id;
  std::optional<std::uint8_t> caption_timing;
  std::optional<AdditionalAribBXMLInfo> bxml_info;
  std::optional<si::DataContentInfo> data_content_info;
  std::vector<ProgramMapDescriptor> descriptors;
  std::vector<KirinoLanguageView> languages;
  std::optional<std::uint8_t> audio_component_type;
  std::optional<bool> main_component;
};

struct ProgramMapSection {
  std::uint16_t program_number = 0;
  std::uint8_t version = 0;
  bool current = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::uint16_t pcr_pid = 0x1fff;
  std::vector<ProgramMapComponent> components;
  std::vector<ProgramMapDescriptor> descriptors;
};

struct ProgramMapLimits {
  std::size_t max_section_bytes = 4096;
  std::size_t max_components = 256;
  std::size_t max_descriptor_bytes = 1024;
  std::size_t max_sections_per_table = 64;
};

struct ProgramMapIdentity {
  std::optional<std::uint16_t> original_network_id;
  std::optional<std::uint16_t> transport_stream_id;
  std::uint16_t service_id = 0;
  std::uint16_t pmt_pid = 0;
  friend bool operator==(const ProgramMapIdentity &, const ProgramMapIdentity &) = default;
};

struct ProgramMapSnapshot {
  ProgramMapIdentity identity;
  std::uint8_t version = 0;
  std::uint64_t revision = 0;
  std::uint16_t pcr_pid = 0x1fff;
  std::vector<ProgramMapComponent> components;
};

/// Accumulates one service's multi-section PMT and publishes only complete,
/// current versions. Invalid/stale updates leave the last complete map intact.
class ProgramMapCatalog final {
public:
  explicit ProgramMapCatalog(ProgramMapLimits limits = {});
  [[nodiscard]] TSSectionStatus ingest(const ProgramMapIdentity &identity,
                                       std::span<const std::byte> section) noexcept;

  [[nodiscard]] const std::optional<ProgramMapSnapshot> &snapshot() const noexcept {
    return snapshot_;
  }

  [[nodiscard]] bool pending() const noexcept { return pending_version_.has_value(); }

  void reset() noexcept;

private:
  ProgramMapLimits limits_;
  std::optional<ProgramMapSnapshot> snapshot_;
  std::optional<ProgramMapIdentity> pending_identity_;
  std::optional<std::uint8_t> pending_version_;
  std::uint8_t pending_last_section_ = 0;
  std::vector<std::optional<ProgramMapSection>> pending_sections_;
  std::vector<std::optional<std::vector<std::byte>>> pending_wire_sections_;
  bool pending_conflict_ = false;
  std::vector<std::vector<std::byte>> committed_wire_sections_;
  std::uint64_t revision_ = 0;
};

[[nodiscard]] TSSectionStatus
parse_program_map_section(std::span<const std::byte> section, ProgramMapSection &out,
                          const ProgramMapLimits &limits = {}) noexcept;

} // namespace kirino::broadcast
