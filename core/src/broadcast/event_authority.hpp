// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "dsmcc_parser.hpp"
#include <array>

namespace kirino::broadcast {
class EventAuthority {
  struct EventScope {
    std::uint16_t pid = 0;
    std::optional<std::uint8_t> component_id;
    std::optional<std::uint32_t> carousel_id;
    std::uint8_t data_event_id = 0;
  };

  struct EventSectionState {
    std::uint8_t version = 0;
    std::uint8_t section_number = 0;
    std::uint8_t last_section_number = 0;
    std::uint8_t data_event_id = 0;
    std::uint16_t group_id = 0;
    bool conflicted = false;
    std::uint16_t pid = 0;
    std::optional<std::uint8_t> component_id;
    std::optional<std::uint32_t> carousel_id;
    std::vector<std::byte> section_bytes;
  };

  struct EventGroupState {
    std::uint16_t group_id = 0;
    std::uint8_t version = 0;
    std::uint8_t last_section_number = 0;
    bool conflicted = false;
    std::array<std::uint64_t, 4> seen_sections{};
  };

  struct EventPayloadSection {
    std::uint8_t version = 0;
    std::uint8_t section_number = 0;
    std::uint8_t data_event_id = 0;
    std::uint16_t group_id = 0;
    std::optional<std::uint64_t> source_offset;
    std::uint64_t first_sequence = 0;
    std::uint64_t last_sequence = 0;
    std::size_t event_count = 0;
    std::size_t npt_reference_count = 0;
  };

  CarouselLimits limits_;
  std::optional<size_t> authority_limit_;

  size_t authority_limit() const { return authority_limit_.value_or(limits_.max_event_history); }

  std::optional<EventScope> event_scope_;
  uint64_t event_sequence_ = 0, event_scope_revision_ = 0, event_gap_revision_ = 0;
  bool event_gap_ = false, event_history_gap_ = false, event_group_registry_exhausted_ = false;
  std::optional<uint64_t> event_history_evicted_through_sequence_;
  std::vector<SemanticEvent> events_;
  std::vector<NPTReferenceObservation> npt_references_, npt_reference_baseline_;
  std::vector<EventPayloadSection> event_payload_sections_;
  std::vector<EventSectionState> event_sections_;
  std::vector<EventGroupState> event_groups_;
  std::vector<uint16_t> evicted_event_group_ids_;
  void mark_event_gap(bool history_lost = true) noexcept;

public:
  explicit EventAuthority(CarouselLimits limits = {}) : limits_(limits) {}

  CarouselStatus accept(std::span<const std::byte>, const TransportContext &,
                        ParsedCarouselMessage &) noexcept;

  const auto &events() const { return events_; }

  const auto &references() const { return npt_references_; }

  const auto &baseline() const { return npt_reference_baseline_; }

  struct Payload {
    std::vector<SemanticEvent> events;
    std::vector<NPTReferenceObservation> references;
  };

  Payload take_payload();
  size_t retained_bytes() const;
  size_t authority_bytes() const;
  size_t authority_count() const;
  bool complete() const;

  uint64_t scope_revision() const { return event_scope_revision_; }

  void set_authority_limit(size_t count) { authority_limit_ = count; }

  void set_limits(CarouselLimits limits) { limits_ = limits; }

  bool observed() const { return !event_groups_.empty(); }

  void note_gap() { mark_event_gap(); }

  bool conflicted() const;
  void discard_exact_copies();

  bool gap() const { return event_gap_; }

  uint64_t loss_revision() const { return event_gap_revision_; }
};
} // namespace kirino::broadcast
