// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kirino::si {

enum class ParseStatus : std::uint8_t {
  ok,
  unchanged,
  truncated,
  invalid_section_length,
  invalid_table,
  invalid_syntax,
  crc_mismatch,
  malformed,
  capacity_exceeded,
  out_of_memory,
  invalid_argument = malformed
};

enum class SupportStatus : std::uint8_t { unknown, supported, unsupported, malformed };
enum class TextDecodeStatus : std::uint8_t {
  unknown,
  raw_only,
  decoded,
  decoded_with_fallback,
  unsupported,
  malformed,
  capacity_exceeded
};
enum class TimeState : std::uint8_t { unknown, valid };

// Parsing is profile-neutral by default. A caller must opt into an ARIB
// operation profile; neither network identifiers nor descriptor presence may
// infer one.
enum class EitProfile : std::uint8_t {
  structural,
  terrestrial_tr_b14,
  bs_tr_b15_v69,
  broadband_cs_tr_b15_v69
};

// The section alone cannot establish whether an LDT entry belongs to global SI
// (全局SI) or local SI (各局SI). Callers with that external context may opt in;
// unknown is deliberately the default.
enum class EitDistributionScope : std::uint8_t { unknown, global, local };

enum class EitTableKind : std::uint8_t { present_following, schedule_basic, schedule_extended };

enum class EitTableScope : std::uint8_t { actual, other };

enum class EitCompleteness : std::uint8_t { partial, present_following_pair, schedule_segment_set };

// A complete observed p/f pair or schedule segment set is not evidence that
// the service's complete horizon has been observed.  Keep that independent
// state explicit so callers cannot confuse the two claims.
enum class EitHorizonState : std::uint8_t { unknown, complete };

enum class ProfileConformance : std::uint8_t { not_checked, conformant, warning, error };

enum EitProfileIssue : std::uint32_t {
  eit_profile_issue_none = 0,
  eit_profile_issue_present_following_range = 1u << 0,
  eit_profile_issue_current_next = 1u << 1,
  eit_profile_issue_running_status = 1u << 2,
  eit_profile_issue_time = 1u << 3,
  eit_profile_issue_context_unknown = 1u << 4,
  eit_profile_issue_parental_rating = 1u << 5,
  eit_profile_issue_ca_contract = 1u << 6,
  eit_profile_issue_component_group = 1u << 7,
  eit_profile_issue_extended_event = 1u << 8,
  eit_profile_issue_text_field_length = 1u << 9,
  eit_profile_issue_ldt_linkage = 1u << 10,
  // data_content has independently testable event-count, descriptor-field,
  // and table-placement rules in TR-B15. Keep these separate so a caller
  // can distinguish a volume warning from a bad descriptor or location.
  eit_profile_issue_data_content_count = 1u << 11,
  eit_profile_issue_data_content_fields = 1u << 12,
  eit_profile_issue_data_content_placement = 1u << 13
};

// The selector of a data_content_descriptor is a separate, bounded bit
// syntax. Keep the wire value even when a future/reserved variant cannot be
// interpreted so SI probing never loses evidence.
enum DataContentSelectorIssue : std::uint32_t {
  data_content_selector_issue_none = 0,
  data_content_selector_issue_reserved = 1u << 0,
  data_content_selector_issue_invalid_value = 1u << 1,
  data_content_selector_issue_truncated = 1u << 2,
  data_content_selector_issue_trailing = 1u << 3,
  data_content_selector_issue_carousel_overflow = 1u << 4
};

struct DataCarousel final {
  std::uint8_t component_tag = 0;
  bool event_section_flag = false;
  bool component_size_flag = false;
  bool default_transaction_id_flag = false;
  bool default_timeout_dii_flag = false;
  bool default_leak_rate_flag = false;
  std::optional<std::uint32_t> component_size;
  std::optional<std::uint32_t> transaction_id;
  std::optional<std::uint32_t> timeout_value_dii;
  std::optional<std::uint32_t> leak_rate;
};

struct DataStoredCarousel final {
  std::uint8_t component_tag = 0;
  bool num_data_event_flag = false;
  bool num_modules_flag = false;
  bool num_resources_flag = false;
  bool compressed_component_size_flag = false;
  bool component_size_flag = false;
  bool default_transaction_id_flag = false;
  bool default_timeout_dii_flag = false;
  bool default_leak_rate_flag = false;
  std::optional<std::uint16_t> num_data_event;
  std::optional<std::uint32_t> num_modules;
  std::optional<std::uint32_t> num_resources;
  std::optional<std::uint32_t> compressed_component_size;
  std::optional<std::uint32_t> component_size;
  std::optional<std::uint32_t> transaction_id;
  std::optional<std::uint32_t> timeout_value_dii;
  std::optional<std::uint32_t> leak_rate;
};

struct DataContentSelectorInfo final {
  // true means the fixed arib_bxml_info prefix was decoded far enough to
  // expose all fields present in the selector; issue_flags still reports
  // reserved values and ambiguous/extra bytes.
  bool parsed = false;
  std::uint32_t issue_flags = data_content_selector_issue_none;
  std::vector<std::byte> raw;
  std::uint8_t transmission_format = 0;
  bool auto_start_flag = false;
  std::uint8_t document_resolution = 0;
  bool use_xml = false;
  bool default_version_flag = false;
  bool independent_flag = false;
  bool content_id_flag = false;
  bool associated_contents_flag = false;
  bool style_for_tv_flag = false;
  bool update_flag = false;
  std::array<char, 3> language{};
  std::optional<std::uint32_t> content_id;
  std::optional<std::uint16_t> content_version;
  std::optional<std::uint16_t> bml_major_version;
  std::optional<std::uint16_t> bml_minor_version;
  std::optional<std::uint16_t> bxml_major_version;
  std::optional<std::uint16_t> bxml_minor_version;
  bool ondemand_retrieval_flag = false;
  bool file_storable_flag = false;
  std::vector<DataCarousel> carousels;
  std::vector<DataStoredCarousel> stored_carousels;
  std::vector<std::byte> trailing_bytes;
};

struct AribString final {
  std::vector<std::byte> raw;
  std::vector<std::byte> utf8;
  TextDecodeStatus decode_status = TextDecodeStatus::raw_only;
  std::size_t invalid_count = 0;
};

struct ExtendedItem final {
  AribString description;
  AribString value;
};

struct ContentEntry final {
  std::uint8_t level1 = 0, level2 = 0, user1 = 0, user2 = 0;
};

struct DccComponent final {
  std::uint8_t component_tag = 0;
  std::uint8_t control_data = 0;
  std::optional<std::uint8_t> digital_recording_control_data;
  std::optional<bool> maximum_rate_flag;
  std::optional<std::uint8_t> copy_control_type;
  std::optional<std::uint8_t> aps;
  std::optional<std::uint8_t> maximum_rate;
};

struct EventGroupReference final {
  std::uint16_t service_id = 0, event_id = 0;
  std::optional<std::uint16_t> original_network_id;
  std::optional<std::uint16_t> transport_stream_id;
};

enum class ParentalRatingMeaning : std::uint8_t { undefined, minimum_age, operator_defined };

struct ParentalRatingEntry final {
  std::array<char, 3> country_code{};
  std::uint8_t raw_rating = 0;
  ParentalRatingMeaning meaning = ParentalRatingMeaning::undefined;
  std::optional<std::uint8_t> minimum_age;
  // Profile applicability is not evaluated by structural parsing.
  std::optional<bool> effective_valid;
};

struct CAContractInfo final {
  std::uint16_t ca_system_id = 0;
  std::uint8_t ca_unit_id = 0;
  std::vector<std::uint8_t> component_tags;
  std::vector<std::byte> contract_verification;
  std::uint8_t fee_name_length = 0;
  std::optional<AribString> fee_name;
};

struct ComponentGroupCAUnit final {
  std::uint8_t ca_unit_id = 0;
  std::vector<std::uint8_t> component_tags;
};

struct ComponentGroup final {
  std::uint8_t component_group_id = 0;
  std::vector<ComponentGroupCAUnit> ca_units;
  std::optional<std::uint8_t> total_bit_rate;
  std::optional<AribString> text;
};

struct ComponentGroupInfo final {
  std::uint8_t group_type = 0;
  bool total_bit_rate_flag = false;
  std::vector<ComponentGroup> groups;
};

struct LdtLinkageEntry final {
  std::uint16_t description_id = 0;
  std::uint8_t reserved_future_use = 0;
  std::uint8_t description_type = 0;
  std::uint8_t reserved_for_future_use = 0;
};

struct LdtLinkageInfo final {
  std::uint16_t original_service_id = 0;
  std::uint16_t transport_stream_id = 0;
  std::uint16_t original_network_id = 0;
  std::vector<LdtLinkageEntry> entries;
};

struct DataContentInfo final {
  std::uint16_t data_component_id = 0;
  std::uint8_t entry_component = 0;
  std::uint8_t selector_length = 0;
  std::vector<std::byte> selector_bytes;
  std::uint8_t num_of_component_ref = 0;
  std::vector<std::uint8_t> component_refs;
  std::array<char, 3> language{};
  std::uint8_t text_length = 0;
  AribString text;
  std::optional<DataContentSelectorInfo> selector_info;
};

[[nodiscard]] std::optional<DataContentInfo>
    parse_data_content_descriptor(std::span<const std::byte>) noexcept;

struct Descriptor final {
  std::uint8_t tag = 0;
  std::vector<std::byte> payload;
  SupportStatus support = SupportStatus::unknown;
  std::optional<std::array<char, 3>> language;
  std::optional<std::uint8_t> descriptor_number;
  std::optional<std::uint8_t> last_descriptor_number;
  std::optional<std::array<char, 3>> second_language;
  std::optional<AribString> text;
  std::optional<AribString> event_name;
  std::optional<AribString> extended_text;
  std::vector<ExtendedItem> extended_items;
  std::optional<std::uint8_t> stream_content;
  std::optional<std::uint8_t> component_type;
  std::optional<std::uint8_t> component_tag;
  std::optional<std::uint8_t> stream_type;
  std::optional<std::uint8_t> simulcast_group_tag;
  std::optional<bool> es_multi_lingual_flag;
  std::optional<bool> main_component_flag;
  std::optional<std::uint8_t> quality_indicator;
  std::optional<std::uint8_t> sampling_rate;
  std::vector<ContentEntry> content_entries;
  std::optional<std::array<char, 3>> rating_country;
  std::optional<std::uint8_t> parental_rating;
  std::optional<std::uint16_t> series_id;
  std::optional<std::uint8_t> repeat_label;
  std::optional<std::uint8_t> program_pattern;
  std::optional<bool> expire_date_valid;
  std::optional<std::array<std::byte, 2>> expire_date;
  std::optional<std::uint16_t> episode_number;
  std::optional<std::uint16_t> last_episode_number;
  std::optional<AribString> series_name;
  std::optional<std::uint8_t> event_group_type;
  std::vector<EventGroupReference> event_group_references;
  std::vector<DccComponent> dcc_components;
  std::optional<std::uint8_t> digital_recording_control_data;
  std::optional<bool> maximum_rate_flag;
  std::optional<bool> component_control_flag;
  std::optional<std::uint8_t> aps;
  std::optional<std::uint8_t> maximum_rate;
  std::optional<std::uint8_t> copy_control_type;
  // Number of source bytes belonging to ARIB string fields.  This is kept
  // separately from the typed fields so profile-invalid fragments still
  // consume the aggregate bounded budget without being presented as
  // decoded/fully supported text.
  std::size_t arib_bytes = 0;
  // Append-only extension fields. Legacy compatibility fields above expose
  // the raw first parental-rating loop entry only; use
  // effective_parental_rating for profile-valid applicability.
  ProfileConformance profile_conformance = ProfileConformance::not_checked;
  std::uint32_t profile_issue_flags = eit_profile_issue_none;
  std::vector<ParentalRatingEntry> parental_ratings;
  std::optional<ParentalRatingEntry> effective_parental_rating;
  std::optional<CAContractInfo> ca_contract_info;
  std::optional<ComponentGroupInfo> component_group_info;
  std::optional<LdtLinkageInfo> ldt_linkage_info;
  std::optional<DataContentInfo> data_content_info;
};

struct ParsedTime final {
  TimeState state = TimeState::unknown;
  std::uint16_t year = 0;
  std::uint8_t month = 0, day = 0, hour = 0, minute = 0, second = 0;
};

struct ExtendedEventGroup;

struct Event final {
  std::uint16_t event_id = 0;
  std::array<std::byte, 5> raw_start_time{};
  ParsedTime start_time{};
  std::array<std::byte, 3> raw_duration{};
  TimeState duration_state = TimeState::unknown;
  std::optional<std::uint32_t> duration_seconds;
  std::uint8_t running_status = 0;
  bool free_ca_mode = false;
  std::vector<Descriptor> descriptors;
  std::vector<ExtendedEventGroup> extended_event_groups;
  // TR-B15 defines effective running status as zero. The raw three-bit
  // value above is always retained; structural parsing uses it as-is.
  std::uint8_t effective_running_status = 0;
};

enum ExtendedEventIssue : std::uint32_t {
  extended_issue_none = 0,
  extended_issue_reordered = 1u << 0,
  extended_issue_duplicate = 1u << 1,
  extended_issue_conflicting_duplicate = 1u << 2,
  extended_issue_missing = 1u << 3,
  extended_issue_inconsistent_last = 1u << 4,
  extended_issue_mixed_language = 1u << 5,
  extended_issue_malformed_item = 1u << 6,
  extended_issue_capacity = 1u << 7
};

struct ExtendedEventItem final {
  std::array<char, 3> language{};
  std::uint8_t first_descriptor_number = 0;
  std::uint8_t last_descriptor_number = 0;
  AribString description;
  AribString value;
  AribString joined_value;
  bool complete = false;
};

struct ExtendedEventGroup final {
  std::array<char, 3> language{};
  std::uint8_t declared_last_descriptor_number = 0;
  bool complete = false;
  bool profile_conformant = true;
  std::uint32_t issue_flags = extended_issue_none;
  std::vector<ExtendedEventItem> items;
};

struct EitSnapshot final {
  std::uint64_t source_generation = 0;
  std::uint8_t table_id = 0;
  bool actual = true;
  bool present_following = true;
  std::uint16_t service_id = 0;
  std::uint16_t transport_stream_id = 0;
  std::uint16_t original_network_id = 0;
  std::uint8_t version_number = 0;
  bool current_next = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::uint8_t segment_last_section_number = 0;
  std::uint8_t last_table_id = 0;
  bool complete = true;
  bool partial = false;
  std::vector<Event> events;
  std::vector<std::byte> raw_section;
  EitProfile profile = EitProfile::structural;
  EitDistributionScope distribution_scope = EitDistributionScope::unknown;
  EitTableKind table_kind = EitTableKind::present_following;
  EitTableScope table_scope = EitTableScope::actual;
  EitHorizonState horizon_state = EitHorizonState::unknown;
  ProfileConformance profile_conformance = ProfileConformance::not_checked;
  std::uint32_t profile_issue_flags = eit_profile_issue_none;
  EitCompleteness completeness = EitCompleteness::partial;
};

struct EpgTable final {
  std::uint8_t table_id = 0;
  bool actual = true;
  std::uint16_t service_id = 0, transport_stream_id = 0, original_network_id = 0;
  std::uint8_t version_number = 0;
  std::uint8_t last_table_id = 0;
  bool current_next = true;
  std::vector<EitSnapshot> sections;
  bool complete = false;
  EitProfile profile = EitProfile::structural;
  EitTableKind table_kind = EitTableKind::present_following;
  EitTableScope table_scope = EitTableScope::actual;
  EitHorizonState horizon_state = EitHorizonState::unknown;
  ProfileConformance profile_conformance = ProfileConformance::not_checked;
  std::uint32_t profile_issue_flags = eit_profile_issue_none;
  EitCompleteness completeness = EitCompleteness::partial;
  // `complete` means the observed p/f pair or schedule segment set is
  // complete. A full service horizon requires external BIT/current-time
  // context and is intentionally never asserted here.
};

// One service entry from the DVB/ARIB SDT service_descriptor (0x48).  SDT
// identity is kept separate from EIT: it enriches a service selected by
// PAT/PMT, but never chooses that service from SDT ordering.
struct SdtService final {
  std::uint16_t service_id = 0;
  std::uint16_t transport_stream_id = 0;
  std::uint16_t original_network_id = 0;
  std::uint8_t version_number = 0;
  bool current_next = true;
  bool complete = false;
  std::uint8_t service_type = 0;
  bool eit_schedule = false;
  bool eit_present_following = false;
  std::uint8_t running_status = 0;
  bool free_ca_mode = false;
  std::optional<AribString> provider_name;
  std::optional<AribString> service_name;
};

struct SdtSnapshot final {
  std::uint64_t source_generation = 0;
  std::uint8_t table_id = 0x42;
  bool actual = true;
  std::uint16_t transport_stream_id = 0;
  std::uint16_t original_network_id = 0;
  std::uint8_t version_number = 0;
  bool current_next = false;
  std::uint8_t section_number = 0;
  std::uint8_t last_section_number = 0;
  std::vector<SdtService> services;
  std::vector<std::byte> raw_section;
  EitProfile profile = EitProfile::structural;
};

struct SdtTable final {
  std::uint8_t table_id = 0x42;
  bool actual = true;
  std::uint16_t transport_stream_id = 0;
  std::uint16_t original_network_id = 0;
  std::uint8_t version_number = 0;
  bool current_next = true;
  std::vector<SdtSnapshot> sections;
  bool complete = false;
};

struct ParseCaps final {
  std::size_t max_events = 64;
  std::size_t max_descriptors = 256;
  std::size_t max_raw_bytes = 64u * 1024u;
  std::size_t max_descriptor_payload_bytes = 64u * 1024u;
  std::size_t max_arib_bytes = 16u * 1024u;
  std::size_t max_total_descriptor_payload_bytes = 64u * 1024u;
  std::size_t max_total_arib_bytes = 64u * 1024u;
  std::size_t max_decoded_arib_bytes = 64u * 1024u;
  std::size_t max_sdt_services = 64;
  std::size_t max_sdt_descriptors = 256;
  std::size_t max_sdt_descriptor_payload_bytes = 64u * 1024u;
  std::size_t max_total_sdt_descriptor_payload_bytes = 64u * 1024u;
  std::size_t max_total_sdt_arib_bytes = 64u * 1024u;
};

struct ParseResult final {
  ParseStatus status = ParseStatus::malformed;
  std::optional<EitSnapshot> snapshot;

  [[nodiscard]] bool valid() const noexcept {
    return status == ParseStatus::ok && snapshot.has_value();
  }
};

[[nodiscard]] ParseResult
parse_eit(std::span<const std::byte> section, ParseCaps caps = {},
          EitProfile profile = EitProfile::structural,
          EitDistributionScope distribution_scope = EitDistributionScope::unknown) noexcept;
[[nodiscard]] bool parse_audio_component(std::span<const std::byte>, Descriptor &) noexcept;

struct SdtParseResult final {
  ParseStatus status = ParseStatus::malformed;
  std::optional<SdtSnapshot> snapshot;

  [[nodiscard]] bool valid() const noexcept {
    return status == ParseStatus::ok && snapshot.has_value();
  }
};

[[nodiscard]] SdtParseResult parse_sdt(std::span<const std::byte> section, ParseCaps caps = {},
                                       EitProfile profile = EitProfile::structural) noexcept;
/// Decodes the bounded TR-B14 SI character stream. Raw bytes are always
/// retained by the caller; failed decode never returns replacement characters.
[[nodiscard]] AribString decode_arib(std::span<const std::byte> bytes,
                                     std::size_t max_utf8_bytes = 64u * 1024u) noexcept;

[[nodiscard]] inline ParseResult parse(std::span<const std::byte> section,
                                       ParseCaps caps = {}) noexcept {
  return parse_eit(section, caps);
}

} // namespace kirino::si
