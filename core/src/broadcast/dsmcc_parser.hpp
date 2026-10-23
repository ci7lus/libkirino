// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <kirino/broadcast.h>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace kirino::broadcast {
enum class CarouselStatus : std::uint8_t {
  accepted,
  incomplete,
  complete,
  duplicate,
  conflict,
  gap,
  malformed,
  crc_mismatch,
  unsupported,
  capacity_exceeded,
  stale
};

enum class CarouselDiagnosticStage : std::uint8_t {
  none,
  transport_packet,
  section,
  dii,
  ddb,
  es,
  decompression,
  entity
};
enum class CarouselDiagnosticReason : std::uint8_t {
  none,
  accepted,
  incomplete,
  duplicate,
  stale,
  continuity_gap,
  malformed,
  crc_mismatch,
  data_event_id_mismatch,
  transaction_mismatch,
  conflict,
  unsupported,
  capacity_exceeded,
  unknown_download,
  unknown_module,
  unknown_size,
  module_version_mismatch,
  invalid_block_number,
  block_sequence_mismatch,
  block_conflict,
  invalid_block_length,
  unsupported_compression,
  decompression_failure,
  entity_malformed,
  entity_capacity,
  module_count_limit,
  module_size_limit,
  inflight_byte_limit,
  inflight_block_limit,
  working_byte_limit,
  decoded_resource_byte_limit,
  retained_byte_limit,
  resource_count_limit,
  entity_metadata_limit,
  entity_header_limit,
  multipart_part_limit,
  entity_depth_limit,
  retained_metadata_limit,
  roster_metadata_limit
};
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::module_count_limit) == 25);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::module_size_limit) == 26);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::inflight_byte_limit) == 27);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::inflight_block_limit) == 28);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::working_byte_limit) == 29);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::decoded_resource_byte_limit) ==
              30);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::retained_byte_limit) == 31);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::resource_count_limit) == 32);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::entity_metadata_limit) == 33);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::entity_header_limit) == 34);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::multipart_part_limit) == 35);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::entity_depth_limit) == 36);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::retained_metadata_limit) == 37);
static_assert(static_cast<std::uint8_t>(CarouselDiagnosticReason::roster_metadata_limit) == 38);
enum class BMLDIIState : std::uint8_t { never_observed, accepted, rejected, reset_after_gap };

struct CarouselCapacityEvidence {
  /// Quantities use the unit named by the diagnostic reason (bytes or items).
  /// observed is current usage; projected includes the candidate; limit is the
  /// cap.
  std::uint64_t observed = 0;
  std::uint64_t projected = 0;
  std::uint64_t limit = 0;
};

struct TransportContext {
  std::uint16_t pid = 0;
  std::uint8_t continuity_counter = 0;
  bool continuity_gap = false; // supplied by the TS section assembler
  std::optional<std::uint64_t> source_offset;
  // component_id is the 8-bit PMT stream_identifier_descriptor component_tag.
  // It is distinct from the 16-bit data_component_id in the PMT descriptor.
  std::optional<std::uint8_t> component_id;
  // PMT reception expectation; 0x0f accepts any data_event_id. Parsed IDs
  // remain exact in their DII, DDB, and ES observations.
  std::optional<std::uint8_t> data_event_id;
  std::optional<std::uint32_t> carousel_id;
};

struct CarouselLimits {
  std::size_t max_section_bytes = 4096;
  std::size_t max_modules = 256;
  std::size_t max_blocks_per_module = 4096;
  std::size_t max_inflight_blocks = 16384;
  std::size_t max_module_bytes = 8u * 1024u * 1024u;
  /// Metadata budget for a staged DII roster and its bounded module state.
  std::size_t max_roster_metadata_bytes = 2u * 1024u * 1024u;
  std::size_t max_working_bytes = 16u * 1024u * 1024u;
  /// Maximum sum of retained resource bodies. Resource objects and headers
  /// are charged to max_retained_metadata_bytes instead.
  std::size_t max_retained_bytes = 32u * 1024u * 1024u;
  std::size_t max_retained_metadata_bytes = 4u * 1024u * 1024u;
  std::size_t max_inflight_bytes = 16u * 1024u * 1024u;
  std::size_t max_resource_count = 4096;
  std::size_t max_resource_bytes = 8u * 1024u * 1024u;
  std::size_t max_entity_header_bytes = 16u * 1024u;
  std::size_t max_multipart_parts = 256;
  std::size_t max_entity_depth = 4;
  std::size_t max_entity_metadata_bytes = 2u * 1024u * 1024u;
  /// Per-component cap for detailed missing indices. The exact total is
  /// always reported by ModuleAssemblyProgress::missing_block_count.
  std::size_t max_progress_missing_block_indices = 65536;
  std::size_t max_event_history = 1024;
  /// Byte ceiling for the retained ordered ES-section suffix, independent
  /// from the larger transactional working-memory peak budget.
  std::size_t max_event_history_bytes = 8u * 1024u * 1024u;
  /// Byte ceiling for exact ES-section copies used by duplicate/conflict
  /// detection. Compact group/version watermarks have a separate count cap.
  std::size_t max_event_registry_bytes = 4u * 1024u * 1024u;
  /// Byte ceiling for active and evicted compact group/version watermarks.
  std::size_t max_event_group_registry_bytes = 1u * 1024u * 1024u;
};

struct ModuleInfo {
  std::uint16_t module_id = 0;
  // ARIB uses zero when the module byte length is not known yet.
  std::uint32_t module_size = 0;
  std::uint8_t module_version = 0;
  std::vector<std::byte> descriptor_bytes;
  std::optional<std::string> declared_type;
  std::optional<std::string> declared_name;
};

inline std::size_t module_info_copy_bytes(const ModuleInfo &info) noexcept {
  return sizeof(ModuleInfo) + info.descriptor_bytes.size() +
         (info.declared_type ? info.declared_type->size() : 0) +
         (info.declared_name ? info.declared_name->size() : 0);
}

struct DownloadInfo {
  std::uint16_t table_id_extension = 0;
  std::uint32_t transaction_id = 0;
  std::uint32_t download_id = 0;
  std::uint8_t data_event_id = 0;
  std::uint16_t block_size = 0;
  std::vector<ModuleInfo> modules;
  std::vector<std::byte> private_descriptor_bytes;
  std::optional<bool> return_to_entry_flag;
};

enum class PayloadOwnership { owned, borrowed };

struct DownloadBlock {
  std::uint16_t table_id_extension = 0;
  std::uint8_t table_version = 0;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::uint32_t download_id = 0;
  std::uint16_t module_id = 0;
  std::uint8_t module_version = 0;
  std::uint16_t block_number = 0;
  std::variant<std::vector<std::byte>, std::span<const std::byte>> payload;

  std::span<const std::byte> bytes() const {
    if (auto owned = std::get_if<std::vector<std::byte>>(&payload))
      return *owned;
    return std::get<std::span<const std::byte>>(payload);
  }
};

struct CarouselCoverage {
  std::size_t advertised_modules = 0;
  std::size_t unknown_size_modules = 0;
  std::size_t complete_modules = 0;
  bool gap = false;
};

struct ModuleListSnapshot {
  /// True after any accepted DII, including a valid empty module roster.
  /// This is independent from source_offset, which may be unavailable.
  bool has_dii = false;
  BMLDIIState dii_state = BMLDIIState::never_observed;
  std::uint16_t pid = 0;
  std::optional<std::uint64_t> source_offset;
  std::optional<std::uint8_t> component_id;
  std::optional<std::uint32_t> carousel_id;
  std::uint8_t data_event_id = 0;
  std::uint32_t download_id = 0;
  std::uint32_t transaction_id = 0;
  std::uint16_t block_size = 0;
  std::uint64_t revision = 0;
  /// Changes only when accepted DII semantic content or its effective
  /// transport context changes. Receipt offsets and progress are excluded.
  std::uint64_t content_revision = 0;
  std::vector<ModuleInfo> modules;
  std::vector<std::byte> private_descriptor_bytes;
  std::optional<bool> return_to_entry_flag;
  bool gap = false;
};

struct ModuleAssemblyProgress {
  std::uint16_t module_id = 0;
  std::uint8_t module_version = 0;
  bool size_known = false;
  std::uint32_t declared_size = 0;
  std::uint32_t expected_block_count = 0;
  std::uint32_t received_block_count = 0;
  std::uint32_t missing_block_count = 0;
  std::uint32_t missing_block_indices_count = 0;
  std::uint32_t received_byte_count = 0;
  bool complete = false;
  bool conflicted = false;
  CarouselStatus last_status = CarouselStatus::incomplete;
  CarouselDiagnosticReason last_reason = CarouselDiagnosticReason::none;
  bool missing_block_indices_complete = true;
  std::vector<std::uint16_t> missing_block_indices;
  std::optional<CarouselCapacityEvidence> last_capacity;
};

enum class EventTimeKind : std::uint8_t { immediate, utc_jst_mjd, npt, relative, unknown };

struct SemanticEvent {
  std::uint8_t component_id = 0;
  std::uint8_t data_event_id = 0;
  std::uint16_t group_id = 0;
  EventTimeKind time_kind = EventTimeKind::unknown;
  std::uint8_t raw_time_mode = 0;
  std::uint64_t raw_time_value = 0;
  std::uint8_t message_type = 0;
  std::uint16_t message_id = 0;
  std::vector<std::byte> private_data;
  /// Known modes retain their exact five time octets; unknown modes retain
  /// the full descriptor because no typed offset into the value is known.
  std::vector<std::byte> raw_time_descriptor;
  std::optional<std::uint64_t> source_offset;
  std::uint64_t sequence = 0;
  std::uint8_t section_version = 0;
  /// Descriptor order within the originating ES section, shared with NPT
  /// references.
  std::optional<std::uint16_t> descriptor_ordinal;
};

struct NPTReferenceObservation {
  std::uint8_t data_event_id = 0;
  std::uint8_t content_id = 0;
  bool post_discontinuity = false;
  std::uint64_t stc_reference_90khz = 0;
  std::int64_t npt_reference = 0;
  std::int16_t scale_numerator = 0;
  std::int16_t scale_denominator = 0;
  std::uint16_t group_id = 0;
  std::uint8_t section_version = 0;
  std::optional<std::uint64_t> source_offset;
  /// Descriptor order within the originating ES section, shared with events.
  std::optional<std::uint16_t> descriptor_ordinal;
  /// Component-local observation sequence, shared with semantic events.
  std::uint64_t sequence = 0;
};

enum class CarouselMessageKind : std::uint8_t { dii, ddb, es, unknown };

struct ParsedCarouselMessage {
  std::uint16_t table_id_extension = 0;
  std::uint8_t section_version = 0;
  bool current_next = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::uint8_t data_event_id = 0;
  CarouselDiagnosticReason diagnostic_reason = CarouselDiagnosticReason::none;
  std::optional<CarouselCapacityEvidence> capacity_evidence;
  CarouselMessageKind kind = CarouselMessageKind::unknown;
  std::optional<DownloadInfo> dii;
  std::optional<DownloadBlock> ddb;
  std::vector<SemanticEvent> events;
  std::vector<NPTReferenceObservation> npt_references;
};

/// Parses one complete ARIB DSM-CC section. Section length and MPEG-2 CRC are
/// checked before any DSM-CC message fields are trusted.
[[nodiscard]] CarouselStatus
parse_ts_dsmcc_section(std::span<const std::byte> section, const TransportContext &context,
                       ParsedCarouselMessage &out, const CarouselLimits &limits = {},
                       PayloadOwnership = PayloadOwnership::owned) noexcept;

/// Parse one STD-B24 general_event_descriptor (tag 0x40). Time values are
/// retained in their native mode; this does not invent an NPT/UTC mapping.
[[nodiscard]] CarouselStatus parse_general_event_descriptor(std::span<const std::byte> descriptor,
                                                            std::uint8_t component_id,
                                                            std::uint8_t data_event_id,
                                                            SemanticEvent &out) noexcept;

struct ComponentContext : TransportContext {
  KirinoObservationID observation{};
  KirinoServiceID service{};
  uint16_t service_id = 0;
  uint64_t request_revision = 0;
  std::optional<uint64_t> completion_source_offset;
};

struct ParseResult {
  CarouselStatus status = CarouselStatus::malformed;
  ParsedCarouselMessage message;
  ComponentContext context;
  size_t wire_size = 0;
  uint8_t table_id = 0;
};

ParseResult parse_dsmcc(std::span<const std::byte>, const ComponentContext &,
                        const CarouselLimits & = {}, PayloadOwnership = PayloadOwnership::owned);
bool parse_module_descriptors(std::span<const std::byte>, uint8_t &, std::optional<uint32_t> &,
                              std::optional<std::string> *, std::optional<std::string> *);
} // namespace kirino::broadcast
