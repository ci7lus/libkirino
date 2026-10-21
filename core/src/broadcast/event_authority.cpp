// SPDX-License-Identifier: MPL-2.0
#include "event_authority.hpp"
#include <algorithm>
#include <limits>

namespace kirino::broadcast {
namespace {
std::optional<std::size_t> semantic_event_cost(const SemanticEvent &event) noexcept {
  std::size_t cost = sizeof(SemanticEvent);
  if (event.private_data.size() > std::numeric_limits<std::size_t>::max() - cost)
    return std::nullopt;
  cost += event.private_data.size();
  if (event.raw_time_descriptor.size() > std::numeric_limits<std::size_t>::max() - cost)
    return std::nullopt;
  return cost + event.raw_time_descriptor.size();
}

bool add_budget_bytes(std::size_t &total, std::size_t amount) noexcept {
  if (amount > std::numeric_limits<std::size_t>::max() - total)
    return false;
  total += amount;
  return true;
}

bool add_budget_array(std::size_t &total, std::size_t count, std::size_t element_size) noexcept {
  if (element_size != 0 && count > std::numeric_limits<std::size_t>::max() / element_size)
    return false;
  return add_budget_bytes(total, count * element_size);
}

} // namespace

void EventAuthority::mark_event_gap(bool history_lost) noexcept {
  if (event_gap_revision_ != std::numeric_limits<std::uint64_t>::max())
    ++event_gap_revision_;
  event_gap_ = true;
  event_history_gap_ = event_history_gap_ || history_lost;
}

CarouselStatus EventAuthority::accept(std::span<const std::byte> section,
                                      const TransportContext &context,
                                      ParsedCarouselMessage &message) noexcept {
  try {
    if (limits_.max_event_history == 0 || authority_limit() == 0) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    const EventScope incoming_scope{context.pid, context.component_id, context.carousel_id,
                                    message.data_event_id};
    const auto same_scope = [](const EventScope &lhs, const EventScope &rhs) noexcept {
      return lhs.pid == rhs.pid && lhs.component_id == rhs.component_id &&
             lhs.carousel_id == rhs.carousel_id && lhs.data_event_id == rhs.data_event_id;
    };
    const bool scope_changed = !event_scope_ || !same_scope(*event_scope_, incoming_scope);
    const bool new_scope = event_scope_ && !same_scope(*event_scope_, incoming_scope);
    if (scope_changed && event_scope_revision_ != std::numeric_limits<std::uint64_t>::max())
      ++event_scope_revision_;
    if (new_scope) {
      events_.clear();
      npt_references_.clear();
      npt_reference_baseline_.clear();
      event_payload_sections_.clear();
      event_sections_.clear();
      event_groups_.clear();
      evicted_event_group_ids_.clear();
      event_group_registry_exhausted_ = false;
      event_sequence_ = 0;
      event_history_evicted_through_sequence_.reset();
      event_gap_ = false;
      event_history_gap_ = false;
    }
    event_scope_ = incoming_scope;

    auto group_it =
        std::find_if(event_groups_.begin(), event_groups_.end(), [&](const EventGroupState &state) {
          return state.group_id == message.table_id_extension;
        });
    const bool has_group = group_it != event_groups_.end();
    const bool group_was_evicted =
        std::find(evicted_event_group_ids_.begin(), evicted_event_group_ids_.end(),
                  message.table_id_extension) != evicted_event_group_ids_.end();
    if (!has_group && (group_was_evicted || event_group_registry_exhausted_)) {
      // The old group watermark was evicted. Its next section could be
      // a delayed stale retransmission, so do not mint a new sequence.
      // Each such input is a new unavailable observation receipt.
      mark_event_gap();
      return CarouselStatus::gap;
    }
    bool replace_group = false;
    if (has_group) {
      const auto version_delta =
          static_cast<std::uint8_t>((message.section_version - group_it->version) & 0x1fu);
      if (version_delta != 0) {
        if (version_delta >= 16u)
          return CarouselStatus::stale;
        replace_group = true;
      } else {
        if (group_it->last_section_number != message.last_section_number) {
          const bool newly_conflicted = !group_it->conflicted;
          group_it->conflicted = true;
          if (newly_conflicted)
            mark_event_gap(false);
          return CarouselStatus::conflict;
        }
        const auto word = static_cast<std::size_t>(message.section_number / 64u);
        const auto bit = std::uint64_t{1} << (message.section_number % 64u);
        if ((group_it->seen_sections[word] & bit) != 0) {
          const auto exact = std::find_if(event_sections_.begin(), event_sections_.end(),
                                          [&](const EventSectionState &state) {
                                            return state.group_id == message.table_id_extension &&
                                                   state.version == message.section_version &&
                                                   state.section_number == message.section_number;
                                          });
          if (exact == event_sections_.end()) {
            // The compact version registry proves that this
            // section was seen, but without exact bytes it cannot
            // distinguish a duplicate from conflicting payload.
            // Keep it suppressed and report unavailable authority.
            // The exact-copy eviction already advanced the loss
            // revision, so replaying this same ambiguous section
            // must not manufacture a second loss receipt.
            return CarouselStatus::gap;
          }
          if (exact->last_section_number == message.last_section_number &&
              exact->section_bytes.size() == section.size() &&
              std::equal(exact->section_bytes.begin(), exact->section_bytes.end(), section.begin()))
            return CarouselStatus::duplicate;
          const bool newly_conflicted = !group_it->conflicted;
          group_it->conflicted = true;
          if (newly_conflicted)
            mark_event_gap(false);
          return CarouselStatus::conflict;
        }
      }
    }

    const bool has_observations = !message.events.empty() || !message.npt_references.empty();
    const auto observation_count = message.events.size() + message.npt_references.size();
    if (observation_count > std::numeric_limits<std::uint64_t>::max() - event_sequence_) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    struct PendingObservation final {
      std::uint16_t ordinal = 0;
      bool is_reference = false;
      std::size_t index = 0;
    };

    std::size_t old_cost = 0;
    for (const auto &event : events_) {
      const auto cost = semantic_event_cost(event);
      if (!cost || !add_budget_bytes(old_cost, *cost)) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }
    if (!add_budget_array(old_cost, npt_references_.size(), sizeof(NPTReferenceObservation)) ||
        !add_budget_array(old_cost, npt_reference_baseline_.size(),
                          sizeof(NPTReferenceObservation)) ||
        !add_budget_array(old_cost, event_payload_sections_.size(), sizeof(EventPayloadSection)) ||
        !add_budget_array(old_cost, event_groups_.size(), sizeof(EventGroupState)) ||
        !add_budget_array(old_cost, evicted_event_group_ids_.size(), sizeof(std::uint16_t))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    for (const auto &known : event_sections_) {
      if (!add_budget_bytes(old_cost, sizeof(EventSectionState)) ||
          !add_budget_bytes(old_cost, known.section_bytes.size())) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }

    std::size_t message_cost = 0;
    for (const auto &event : message.events) {
      const auto cost = semantic_event_cost(event);
      if (!cost || !add_budget_bytes(message_cost, *cost)) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }
    if (!add_budget_array(message_cost, message.npt_references.size(),
                          sizeof(NPTReferenceObservation))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    std::size_t retained_suffix_bytes = 0;
    for (const auto &event : events_) {
      const auto cost = semantic_event_cost(event);
      if (!cost || !add_budget_bytes(retained_suffix_bytes, *cost)) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }
    if (!add_budget_array(retained_suffix_bytes, npt_references_.size(),
                          sizeof(NPTReferenceObservation)) ||
        !add_budget_array(retained_suffix_bytes, event_payload_sections_.size(),
                          sizeof(EventPayloadSection))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    std::size_t candidate_suffix_bytes = message_cost;
    if (has_observations &&
        !add_budget_bytes(candidate_suffix_bytes, sizeof(EventPayloadSection))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    if (candidate_suffix_bytes > limits_.max_event_history_bytes) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    std::size_t prefix_evictions = 0;
    std::size_t retained_event_count = events_.size();
    std::size_t retained_reference_count = npt_references_.size();
    while (prefix_evictions < event_payload_sections_.size()) {
      const bool count_fits =
          retained_event_count + message.events.size() <= limits_.max_event_history &&
          retained_reference_count + message.npt_references.size() <= limits_.max_event_history &&
          event_payload_sections_.size() - prefix_evictions + (has_observations ? 1u : 0u) <=
              limits_.max_event_history;
      const bool bytes_fit = candidate_suffix_bytes <=
                             limits_.max_event_history_bytes -
                                 std::min(retained_suffix_bytes, limits_.max_event_history_bytes);
      if (count_fits && bytes_fit)
        break;
      const auto &oldest = event_payload_sections_[prefix_evictions++];
      retained_event_count -= oldest.event_count;
      retained_reference_count -= oldest.npt_reference_count;
      retained_suffix_bytes -= sizeof(EventPayloadSection);
      for (const auto &event : events_) {
        if (event.sequence >= oldest.first_sequence && event.sequence <= oldest.last_sequence) {
          const auto cost = semantic_event_cost(event);
          if (cost)
            retained_suffix_bytes -= *cost;
        }
      }
      for (const auto &reference : npt_references_) {
        if (reference.sequence >= oldest.first_sequence &&
            reference.sequence <= oldest.last_sequence)
          retained_suffix_bytes -= sizeof(NPTReferenceObservation);
      }
    }
    const bool count_fits =
        retained_event_count + message.events.size() <= limits_.max_event_history &&
        retained_reference_count + message.npt_references.size() <= limits_.max_event_history &&
        event_payload_sections_.size() - prefix_evictions + (has_observations ? 1u : 0u) <=
            limits_.max_event_history &&
        candidate_suffix_bytes <=
            limits_.max_event_history_bytes -
                std::min(retained_suffix_bytes, limits_.max_event_history_bytes);
    if (!count_fits) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    const bool evict_group = !has_group && event_groups_.size() >= authority_limit();
    if (evict_group && evicted_event_group_ids_.size() >= authority_limit()) {
      // We cannot remember another evicted ID within the configured
      // watermark bound. Freeze admission of unknown groups rather than
      // later mistaking a stale section for a newly observed group.
      event_group_registry_exhausted_ = true;
      mark_event_gap();
      return CarouselStatus::gap;
    }
    std::size_t current_group_registry_bytes = 0;
    if (!add_budget_array(current_group_registry_bytes, event_groups_.size(),
                          sizeof(EventGroupState)) ||
        !add_budget_array(current_group_registry_bytes, evicted_event_group_ids_.size(),
                          sizeof(std::uint16_t))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    std::size_t next_group_registry_bytes = current_group_registry_bytes;
    bool group_registry_budget_ok = true;
    if (evict_group) {
      if (sizeof(EventGroupState) > next_group_registry_bytes)
        group_registry_budget_ok = false;
      else
        next_group_registry_bytes -= sizeof(EventGroupState);
    }
    if (group_registry_budget_ok && !has_group)
      group_registry_budget_ok =
          add_budget_bytes(next_group_registry_bytes, sizeof(EventGroupState));
    if (group_registry_budget_ok && evict_group)
      group_registry_budget_ok = add_budget_bytes(next_group_registry_bytes, sizeof(std::uint16_t));
    if (!group_registry_budget_ok ||
        next_group_registry_bytes > limits_.max_event_group_registry_bytes) {
      if (evict_group)
        event_group_registry_exhausted_ = true;
      mark_event_gap();
      return evict_group ? CarouselStatus::gap : CarouselStatus::capacity_exceeded;
    }
    const auto evicted_group_id =
        evict_group ? std::optional<std::uint16_t>(event_groups_.front().group_id) : std::nullopt;
    const auto registry_group_removed = [&](const EventSectionState &state) noexcept {
      return (replace_group && state.group_id == message.table_id_extension) ||
             (evicted_group_id && state.group_id == *evicted_group_id);
    };
    std::size_t registry_removals = 0;
    std::size_t registry_bytes_after_group_removal = 0;
    for (const auto &state : event_sections_) {
      if (registry_group_removed(state)) {
        ++registry_removals;
        continue;
      }
      if (!add_budget_bytes(registry_bytes_after_group_removal, sizeof(EventSectionState)) ||
          !add_budget_bytes(registry_bytes_after_group_removal, state.section_bytes.size())) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }
    const auto candidate_registry_cost = sizeof(EventSectionState) + section.size();
    if (candidate_registry_cost > limits_.max_event_registry_bytes) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    std::size_t registry_victim_count = 0;
    std::size_t registry_victim_bytes = 0;
    const auto registry_count_after_group_removal = event_sections_.size() - registry_removals;
    for (const auto &state : event_sections_) {
      if (registry_group_removed(state))
        continue;
      const bool count_fits =
          registry_count_after_group_removal - registry_victim_count + 1u <= authority_limit();
      const bool bytes_fit =
          candidate_registry_cost <=
          limits_.max_event_registry_bytes -
              std::min(registry_bytes_after_group_removal - registry_victim_bytes,
                       limits_.max_event_registry_bytes);
      if (count_fits && bytes_fit)
        break;
      ++registry_victim_count;
      registry_victim_bytes += sizeof(EventSectionState) + state.section_bytes.size();
    }
    const bool registry_fits =
        registry_count_after_group_removal - registry_victim_count + 1u <= authority_limit() &&
        candidate_registry_cost <=
            limits_.max_event_registry_bytes -
                std::min(registry_bytes_after_group_removal - registry_victim_bytes,
                         limits_.max_event_registry_bytes);
    if (!registry_fits) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    registry_removals += registry_victim_count;

    std::size_t baseline_unique_additions = 0;
    for (std::size_t i = 0; i < message.npt_references.size(); ++i) {
      const auto &candidate = message.npt_references[i];
      const auto retained =
          std::find_if(npt_reference_baseline_.begin(), npt_reference_baseline_.end(),
                       [&](const NPTReferenceObservation &reference) {
                         return reference.data_event_id == candidate.data_event_id &&
                                reference.content_id == candidate.content_id;
                       });
      bool seen_in_candidate = false;
      for (std::size_t prior = 0; prior < i; ++prior) {
        const auto &reference = message.npt_references[prior];
        if (reference.data_event_id == candidate.data_event_id &&
            reference.content_id == candidate.content_id) {
          seen_in_candidate = true;
          break;
        }
      }
      if (retained == npt_reference_baseline_.end() && !seen_in_candidate)
        ++baseline_unique_additions;
    }
    const auto uncapped_baseline_count = npt_reference_baseline_.size() + baseline_unique_additions;
    const auto final_baseline_count = std::min(uncapped_baseline_count, limits_.max_event_history);
    const bool baseline_eviction = uncapped_baseline_count > limits_.max_event_history;

    std::size_t final_cost = old_cost;
    const auto subtract_cost = [&](std::size_t amount) noexcept {
      if (amount > final_cost)
        return false;
      final_cost -= amount;
      return true;
    };
    for (std::size_t i = 0; i < prefix_evictions; ++i) {
      const auto &payload = event_payload_sections_[i];
      if (!subtract_cost(sizeof(EventPayloadSection))) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
      for (const auto &event : events_) {
        if (event.sequence >= payload.first_sequence && event.sequence <= payload.last_sequence) {
          const auto cost = semantic_event_cost(event);
          if (!cost || !subtract_cost(*cost)) {
            mark_event_gap();
            return CarouselStatus::capacity_exceeded;
          }
        }
      }
      for (const auto &reference : npt_references_) {
        if (reference.sequence >= payload.first_sequence &&
            reference.sequence <= payload.last_sequence &&
            !subtract_cost(sizeof(NPTReferenceObservation))) {
          mark_event_gap();
          return CarouselStatus::capacity_exceeded;
        }
      }
    }
    std::size_t preceding_nonremoved = 0;
    for (const auto &state : event_sections_) {
      const bool removed_for_group = registry_group_removed(state);
      const bool removed_for_space =
          !removed_for_group && preceding_nonremoved < registry_victim_count;
      if (!removed_for_group)
        ++preceding_nonremoved;
      if ((removed_for_group || removed_for_space) &&
          (!subtract_cost(sizeof(EventSectionState)) ||
           !subtract_cost(state.section_bytes.size()))) {
        mark_event_gap();
        return CarouselStatus::capacity_exceeded;
      }
    }
    if (evict_group && !subtract_cost(sizeof(EventGroupState))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    if (!subtract_cost(npt_reference_baseline_.size() * sizeof(NPTReferenceObservation))) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }
    std::size_t added_persistent_cost = message_cost;
    if (!add_budget_bytes(added_persistent_cost, sizeof(EventSectionState)) ||
        !add_budget_bytes(added_persistent_cost, section.size()) ||
        (has_observations &&
         !add_budget_bytes(added_persistent_cost, sizeof(EventPayloadSection))) ||
        (!has_group && !add_budget_bytes(added_persistent_cost, sizeof(EventGroupState))) ||
        (evict_group && !add_budget_bytes(added_persistent_cost, sizeof(std::uint16_t))) ||
        !add_budget_array(added_persistent_cost, final_baseline_count,
                          sizeof(NPTReferenceObservation)) ||
        !add_budget_bytes(final_cost, added_persistent_cost)) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    std::size_t staging_cost = old_cost;
    if (!add_budget_bytes(staging_cost, message_cost) ||
        !add_budget_bytes(staging_cost, sizeof(EventSectionState)) ||
        !add_budget_bytes(staging_cost, section.size()) ||
        (has_observations && !add_budget_bytes(staging_cost, sizeof(EventPayloadSection))) ||
        (!has_group && !add_budget_bytes(staging_cost, sizeof(EventGroupState))) ||
        (evict_group && !add_budget_bytes(staging_cost, sizeof(std::uint16_t))) ||
        !add_budget_array(staging_cost, final_baseline_count, sizeof(NPTReferenceObservation)) ||
        !add_budget_array(staging_cost, observation_count, sizeof(PendingObservation)) ||
        !add_budget_array(staging_cost, retained_event_count + message.events.size(),
                          sizeof(SemanticEvent)) ||
        !add_budget_array(staging_cost, retained_reference_count + message.npt_references.size(),
                          sizeof(NPTReferenceObservation)) ||
        final_cost > limits_.max_working_bytes || staging_cost > limits_.max_working_bytes) {
      mark_event_gap();
      return CarouselStatus::capacity_exceeded;
    }

    std::vector<PendingObservation> order;
    order.reserve(observation_count);
    for (std::size_t i = 0; i < message.events.size(); ++i) {
      if (!message.events[i].descriptor_ordinal) {
        mark_event_gap();
        return CarouselStatus::malformed;
      }
      order.push_back({*message.events[i].descriptor_ordinal, false, i});
    }
    for (std::size_t i = 0; i < message.npt_references.size(); ++i) {
      if (!message.npt_references[i].descriptor_ordinal) {
        mark_event_gap();
        return CarouselStatus::malformed;
      }
      order.push_back({*message.npt_references[i].descriptor_ordinal, true, i});
    }
    std::sort(order.begin(), order.end(),
              [](const PendingObservation &lhs, const PendingObservation &rhs) {
                return lhs.ordinal < rhs.ordinal;
              });
    for (std::size_t i = 1; i < order.size(); ++i) {
      if (order[i - 1].ordinal == order[i].ordinal) {
        mark_event_gap();
        return CarouselStatus::malformed;
      }
    }

    for (auto &event : message.events) {
      event.component_id = context.component_id.value_or(0);
      event.source_offset = context.source_offset;
      event.section_version = message.section_version;
    }
    for (auto &reference : message.npt_references) {
      reference.source_offset = context.source_offset;
      reference.group_id = message.table_id_extension;
      reference.section_version = message.section_version;
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
      const auto sequence = event_sequence_ + static_cast<std::uint64_t>(i) + 1u;
      const auto &item = order[i];
      if (item.is_reference)
        message.npt_references[item.index].sequence = sequence;
      else
        message.events[item.index].sequence = sequence;
    }

    EventSectionState section_state;
    section_state.version = message.section_version;
    section_state.section_number = message.section_number;
    section_state.last_section_number = message.last_section_number;
    section_state.data_event_id = message.data_event_id;
    section_state.group_id = message.table_id_extension;
    section_state.pid = context.pid;
    section_state.component_id = context.component_id;
    section_state.carousel_id = context.carousel_id;
    section_state.section_bytes.assign(section.begin(), section.end());

    EventPayloadSection payload_state;
    payload_state.version = message.section_version;
    payload_state.section_number = message.section_number;
    payload_state.data_event_id = message.data_event_id;
    payload_state.group_id = message.table_id_extension;
    payload_state.source_offset = context.source_offset;
    payload_state.event_count = message.events.size();
    payload_state.npt_reference_count = message.npt_references.size();
    if (!order.empty()) {
      payload_state.first_sequence = event_sequence_ + 1u;
      payload_state.last_sequence = event_sequence_ + static_cast<std::uint64_t>(order.size());
    }

    auto next_baseline = npt_reference_baseline_;
    bool baseline_lost = baseline_eviction;
    for (const auto &reference : message.npt_references) {
      const auto found = std::find_if(next_baseline.begin(), next_baseline.end(),
                                      [&](const NPTReferenceObservation &known) {
                                        return known.data_event_id == reference.data_event_id &&
                                               known.content_id == reference.content_id;
                                      });
      if (found != next_baseline.end()) {
        *found = reference;
      } else if (limits_.max_event_history != 0) {
        if (next_baseline.size() >= limits_.max_event_history) {
          next_baseline.erase(next_baseline.begin());
          baseline_lost = true;
        }
        next_baseline.push_back(reference);
      } else {
        baseline_lost = true;
      }
    }

    const auto final_event_count = retained_event_count + message.events.size();
    const auto final_reference_count = retained_reference_count + message.npt_references.size();
    const auto final_payload_section_count =
        event_payload_sections_.size() - prefix_evictions + (has_observations ? 1u : 0u);
    const auto final_registry_count = event_sections_.size() - registry_removals + 1u;
    const auto final_group_count =
        event_groups_.size() - (evict_group ? 1u : 0u) + (has_group ? 0u : 1u);
    events_.reserve(std::max(events_.size(), final_event_count));
    npt_references_.reserve(std::max(npt_references_.size(), final_reference_count));
    event_payload_sections_.reserve(
        std::max(event_payload_sections_.size(), final_payload_section_count));
    event_sections_.reserve(std::max(event_sections_.size(), final_registry_count));
    event_groups_.reserve(std::max(event_groups_.size(), final_group_count));
    if (evict_group)
      evicted_event_group_ids_.reserve(evicted_event_group_ids_.size() + 1u);

    std::optional<std::uint64_t> evicted_through;
    for (std::size_t i = 0; i < prefix_evictions; ++i) {
      const auto &oldest = event_payload_sections_[i];
      if (!evicted_through || oldest.last_sequence > *evicted_through)
        evicted_through = oldest.last_sequence;
    }
    if (evicted_through && (!event_history_evicted_through_sequence_ ||
                            *evicted_through > *event_history_evicted_through_sequence_))
      event_history_evicted_through_sequence_ = evicted_through;
    if (prefix_evictions != 0) {
      const auto first_evicted_sequence = event_payload_sections_.front().first_sequence;
      const auto last_evicted_sequence =
          event_payload_sections_[prefix_evictions - 1u].last_sequence;
      std::erase_if(events_, [&](const SemanticEvent &event) {
        return event.sequence >= first_evicted_sequence && event.sequence <= last_evicted_sequence;
      });
      std::erase_if(npt_references_, [&](const NPTReferenceObservation &reference) {
        return reference.sequence >= first_evicted_sequence &&
               reference.sequence <= last_evicted_sequence;
      });
      event_payload_sections_.erase(event_payload_sections_.begin(),
                                    event_payload_sections_.begin() +
                                        static_cast<std::ptrdiff_t>(prefix_evictions));
    }

    if (replace_group || evicted_group_id) {
      std::erase_if(event_sections_, [&](const EventSectionState &state) {
        return (replace_group && state.group_id == message.table_id_extension) ||
               (evicted_group_id && state.group_id == *evicted_group_id);
      });
    }
    if (registry_victim_count != 0) {
      event_sections_.erase(event_sections_.begin(),
                            event_sections_.begin() +
                                static_cast<std::ptrdiff_t>(registry_victim_count));
    }
    if (evict_group) {
      evicted_event_group_ids_.push_back(*evicted_group_id);
      event_groups_.erase(event_groups_.begin());
    }
    group_it =
        std::find_if(event_groups_.begin(), event_groups_.end(), [&](const EventGroupState &state) {
          return state.group_id == message.table_id_extension;
        });
    if (group_it == event_groups_.end()) {
      EventGroupState group_state;
      group_state.group_id = message.table_id_extension;
      group_state.version = message.section_version;
      group_state.last_section_number = message.last_section_number;
      event_groups_.push_back(group_state);
      group_it = std::prev(event_groups_.end());
    } else if (replace_group) {
      group_it->version = message.section_version;
      group_it->last_section_number = message.last_section_number;
      group_it->conflicted = false;
      group_it->seen_sections = {};
    }
    const auto seen_word = static_cast<std::size_t>(message.section_number / 64u);
    const auto seen_bit = std::uint64_t{1} << (message.section_number % 64u);
    group_it->seen_sections[seen_word] |= seen_bit;

    for (auto &event : message.events)
      events_.push_back(std::move(event));
    for (const auto &reference : message.npt_references)
      npt_references_.push_back(reference);
    if (has_observations)
      event_payload_sections_.push_back(payload_state);
    event_sections_.push_back(std::move(section_state));
    npt_reference_baseline_.swap(next_baseline);
    event_sequence_ += static_cast<std::uint64_t>(observation_count);

    const bool any_conflicted =
        std::any_of(event_groups_.begin(), event_groups_.end(),
                    [](const EventGroupState &state) { return state.conflicted; });
    // Payload suffix turnover is ordinary bounded retention. Its
    // evicted-through sequence lets each consumer decide whether it lost
    // unread observations, so do not advance the actual-loss revision.
    if (evict_group || registry_victim_count != 0 || baseline_lost)
      mark_event_gap();
    event_gap_ = event_history_gap_ || any_conflicted;
    return CarouselStatus::accepted;
  } catch (...) {
    mark_event_gap();
    return CarouselStatus::capacity_exceeded;
  }
}

EventAuthority::Payload EventAuthority::take_payload() {
  Payload out{std::move(events_), std::move(npt_references_)};
  std::vector<EventPayloadSection>{}.swap(event_payload_sections_);
  return out;
}

size_t EventAuthority::authority_count() const {
  return event_sections_.size() + event_groups_.size() + evicted_event_group_ids_.size();
}

size_t EventAuthority::authority_bytes() const {
  size_t bytes = event_sections_.capacity() * sizeof(EventSectionState) +
                 event_groups_.capacity() * sizeof(EventGroupState) +
                 evicted_event_group_ids_.capacity() * sizeof(uint16_t);
  for (const auto &section : event_sections_)
    bytes += section.section_bytes.capacity();
  return bytes;
}

size_t EventAuthority::retained_bytes() const {
  size_t bytes = sizeof(EventAuthority) + 128 + authority_bytes() +
                 events_.capacity() * sizeof(SemanticEvent) +
                 npt_references_.capacity() * sizeof(NPTReferenceObservation) +
                 npt_reference_baseline_.capacity() * sizeof(NPTReferenceObservation) +
                 event_payload_sections_.capacity() * sizeof(EventPayloadSection);
  for (const auto &event : events_)
    bytes += event.private_data.capacity() + event.raw_time_descriptor.capacity();
  return bytes;
}

bool EventAuthority::complete() const {
  for (const auto &group : event_groups_) {
    if (group.conflicted)
      continue;
    bool complete = true;
    for (size_t section = 0; section <= group.last_section_number; ++section)
      complete &= (group.seen_sections[section / 64] & (uint64_t(1) << (section % 64))) != 0;
    if (complete)
      return true;
  }
  return false;
}

bool EventAuthority::conflicted() const {
  return std::any_of(event_groups_.begin(), event_groups_.end(),
                     [](const auto &group) { return group.conflicted; });
}

void EventAuthority::discard_exact_copies() {
  std::vector<EventSectionState>{}.swap(event_sections_);
  mark_event_gap();
}
} // namespace kirino::broadcast
