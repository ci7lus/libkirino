// SPDX-License-Identifier: MPL-2.0
#include "detail/section_assembler.hpp"
#include "detail/section_crc.hpp"
#include "detail/table_parser.hpp"
#include "si_work.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <utility>

namespace kirino::broadcast {
namespace {

std::uint8_t u8(std::byte value) noexcept { return std::to_integer<std::uint8_t>(value); }

std::uint16_t u16(const std::byte *p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(p[0])) << 8u) | u8(p[1]));
}

TSSectionStatus parse_additional_bxml(std::span<const std::byte> bytes,
                                      AdditionalAribBXMLInfo &out) {
  if (bytes.empty())
    return TSSectionStatus::malformed;
  AdditionalAribBXMLInfo value;
  value.raw.assign(bytes.begin(), bytes.end());
  std::size_t pos = 0;
  const auto first = u8(bytes[pos++]);
  value.transmission_format = static_cast<std::uint8_t>((first >> 6u) & 3u);
  value.entry_point = (first & 0x20u) != 0;
  if (value.entry_point) {
    if (pos >= bytes.size())
      return TSSectionStatus::malformed;
    const auto flags = u8(bytes[pos++]);
    AdditionalAribEntryPointInfo info;
    info.auto_start = (first & 0x10u) != 0;
    info.document_resolution = static_cast<std::uint8_t>(first & 0x0fu);
    info.use_xml = (flags & 0x80u) != 0;
    info.default_version = (flags & 0x40u) != 0;
    info.independent = (flags & 0x20u) != 0;
    info.style_for_tv = (flags & 0x10u) != 0;
    if (info.default_version) {
      info.bml_major_version = 1;
      info.bml_minor_version = 0;
    } else {
      if (bytes.size() - pos < 4u)
        return TSSectionStatus::malformed;
      info.bml_major_version = u16(bytes.data() + pos);
      pos += 2;
      info.bml_minor_version = u16(bytes.data() + pos);
      pos += 2;
      if (info.use_xml) {
        if (bytes.size() - pos < 4u)
          return TSSectionStatus::malformed;
        info.bxml_major_version = u16(bytes.data() + pos);
        pos += 2;
        info.bxml_minor_version = u16(bytes.data() + pos);
        pos += 2;
      }
    }
    value.entry_point_info = info;
  }
  // When entry_point_flag is zero, reserved_future_use is five bits in the
  // already-consumed header octet; it does not occupy a separate byte.
  if (value.transmission_format == 0) {
    if (bytes.size() - pos < 2u)
      return TSSectionStatus::malformed;
    const auto flags = u8(bytes[pos++]);
    AdditionalAribCarouselInfo carousel;
    carousel.data_event_id = static_cast<std::uint8_t>(flags >> 4u);
    carousel.event_section = (flags & 0x08u) != 0;
    const auto retrieval = u8(bytes[pos++]);
    carousel.on_demand_retrieval = (retrieval & 0x80u) != 0;
    carousel.file_storable = (retrieval & 0x40u) != 0;
    carousel.start_priority = static_cast<std::uint8_t>((retrieval >> 5u) & 1u);
    value.carousel_info = carousel;
  } else if (value.transmission_format == 1) {
    if (pos >= bytes.size())
      return TSSectionStatus::malformed;
    ++pos; // reserved byte for storage-only delivery
  }
  // Preserve future/reserved bytes in raw, but reject truncation of all defined
  // fields.
  out = std::move(value);
  return TSSectionStatus::accepted;
}

} // namespace

TSSectionExtractor::TSSectionExtractor(TSSectionLimits limits) : limits_(limits) {}

TSSectionStatus TSSectionExtractor::subscribe(std::uint16_t pid) noexcept {
  if (pid >= 0x1fffu)
    return TSSectionStatus::malformed;
  if (pids_.contains(pid))
    return TSSectionStatus::duplicate;
  if (pids_.size() >= limits_.max_tracked_pids)
    return TSSectionStatus::capacity_exceeded;
  try {
    pids_.emplace(pid, PIDState{});
    return TSSectionStatus::accepted;
  } catch (...) {
    return TSSectionStatus::capacity_exceeded;
  }
}

void TSSectionExtractor::unsubscribe(std::uint16_t pid) noexcept {
  auto found = pids_.find(pid);
  if (found != pids_.end()) {
    retained_bytes_ -=
        found->second.partial.size() + (found->second.has_previous_packet ? 188u : 0u);
    pids_.erase(found);
  }
}

void TSSectionExtractor::reset() noexcept {
  retained_bytes_ = 0;
  for (auto &[pid, state] : pids_) {
    (void)pid;
    state = {};
  }
}

TSSectionFeedResult TSSectionExtractor::feed_packet(std::span<const std::byte> packet,
                                                    std::uint64_t source_offset) noexcept {
  TSSectionFeedResult result;
  PIDState *active_state = nullptr;

  struct RetainedUpdate {
    size_t &total;
    PIDState *state = nullptr;
    size_t before = 0;

    ~RetainedUpdate() {
      if (state)
        total = total - before + state->partial.size() + (state->has_previous_packet ? 188u : 0u);
    }
  } update{retained_bytes_};

  try {
    if (packet.size() != 188u || packet.size() > limits_.max_packet_bytes ||
        u8(packet[0]) != 0x47u ||
        source_offset > std::numeric_limits<std::uint64_t>::max() - 188u) {
      result.status = TSSectionStatus::malformed;
      return result;
    }
    const auto b1 = u8(packet[1]);
    const auto b2 = u8(packet[2]);
    const auto b3 = u8(packet[3]);
    const auto pid = static_cast<std::uint16_t>(((b1 & 0x1fu) << 8u) | b2);
    auto found = pids_.find(pid);
    if (found == pids_.end()) {
      result.status = TSSectionStatus::unsupported;
      return result;
    }
    auto &state = found->second;
    active_state = &state;
    update.state = &state;
    update.before = state.partial.size() + (state.has_previous_packet ? 188u : 0u);
    const bool tei = (b1 & 0x80u) != 0;
    const bool pusi = (b1 & 0x40u) != 0;
    const auto scrambling = static_cast<std::uint8_t>((b3 >> 6u) & 3u);
    const auto adaptation_control = static_cast<std::uint8_t>((b3 >> 4u) & 3u);
    const auto cc = static_cast<std::uint8_t>(b3 & 0x0fu);
    if (adaptation_control == 0) {
      state.partial.clear();
      state.expected_size.reset();
      state.sticky_gap = true;
      result.status = TSSectionStatus::malformed;
      return result;
    }
    std::size_t payload = 4;
    bool discontinuity = false;
    if (adaptation_control & 2u) {
      const auto adaptation_length = static_cast<std::size_t>(u8(packet[payload]));
      if (adaptation_length > packet.size() - payload - 1u) {
        state.partial.clear();
        state.expected_size.reset();
        state.sticky_gap = true;
        result.status = TSSectionStatus::malformed;
        return result;
      }
      if (adaptation_length)
        discontinuity = (u8(packet[payload + 1u]) & 0x80u) != 0;
      payload += adaptation_length + 1u;
    }
    const bool has_payload = (adaptation_control & 1u) != 0 && payload < packet.size();
    if (discontinuity) {
      state.partial.clear();
      state.expected_size.reset();
      state.last_payload_cc.reset();
      state.has_previous_packet = false;
      state.sticky_gap = true;
    }
    if (tei || scrambling) {
      state.partial.clear();
      state.expected_size.reset();
      if (has_payload)
        state.last_payload_cc = cc;
      state.sticky_gap = true;
      result.status = TSSectionStatus::gap;
      return result;
    }
    if (!has_payload) {
      result.status = discontinuity ? TSSectionStatus::gap : TSSectionStatus::incomplete;
      return result;
    }
    if (state.last_payload_cc) {
      if (cc == *state.last_payload_cc) {
        if (state.has_previous_packet &&
            std::equal(packet.begin(), packet.end(), state.previous_packet.begin())) {
          result.status = TSSectionStatus::duplicate;
          return result;
        }
        state.partial.clear();
        state.expected_size.reset();
        state.sticky_gap = true;
      }
      const auto expected = static_cast<std::uint8_t>((*state.last_payload_cc + 1u) & 0x0fu);
      if (cc != expected && cc != *state.last_payload_cc) {
        state.partial.clear();
        state.expected_size.reset();
        state.sticky_gap = true;
      }
    }
    state.last_payload_cc = cc;
    std::copy(packet.begin(), packet.end(), state.previous_packet.begin());
    state.has_previous_packet = true;
    auto status = state.sticky_gap ? TSSectionStatus::gap : TSSectionStatus::incomplete;
    const auto emit = [&](std::vector<std::byte> &&section, std::uint64_t start_offset,
                          std::uint64_t completion_offset) {
      if (result.sections.size() >= limits_.max_sections_per_packet) {
        state.sticky_gap = true;
        status = TSSectionStatus::capacity_exceeded;
        return false;
      }
      TSSectionObservation observation;
      observation.pid = pid;
      observation.continuity_counter = cc;
      observation.source_offset = start_offset;
      observation.gap_before = state.sticky_gap;
      observation.completion_source_offset = completion_offset;
      kirino::analysis::count_work(kirino::analysis::Work::assembly, section.size());
      observation.bytes = std::move(section);
      result.sections.push_back(std::move(observation));
      state.sticky_gap = false;
      status = TSSectionStatus::accepted;
      return true;
    };
    const auto append = [&](std::span<const std::byte> bytes, std::uint64_t first_offset,
                            bool allow_new) -> bool {
      std::size_t pos = 0;
      while (pos < bytes.size()) {
        if (state.partial.empty()) {
          if (!allow_new || u8(bytes[pos]) == 0xffu)
            return true;
          state.partial_source_offset = first_offset + pos;
          state.expected_size.reset();
        }
        if (!state.expected_size && state.partial.size() < 3u) {
          const auto count = std::min<std::size_t>(3u - state.partial.size(), bytes.size() - pos);
          state.partial.insert(state.partial.end(),
                               bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                               bytes.begin() + static_cast<std::ptrdiff_t>(pos + count));
          pos += count;
          if (state.partial.size() < 3u)
            return true;
          const auto length = static_cast<std::size_t>(((u8(state.partial[1]) & 0x0fu) << 8u) |
                                                       u8(state.partial[2]));
          if ((u8(state.partial[1]) & 0x30u) != 0x30u || length < 4u || length > 4093u ||
              length + 3u > limits_.max_section_bytes) {
            state.partial.clear();
            state.expected_size.reset();
            state.sticky_gap = true;
            status = TSSectionStatus::malformed;
            return false;
          }
          state.expected_size = length + 3u;
          state.partial.reserve(*state.expected_size);
        }
        const auto need = *state.expected_size - state.partial.size();
        const auto count = std::min(need, bytes.size() - pos);
        state.partial.insert(state.partial.end(), bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                             bytes.begin() + static_cast<std::ptrdiff_t>(pos + count));
        pos += count;
        if (state.partial.size() == *state.expected_size) {
          auto complete = std::move(state.partial);
          state.partial.clear();
          state.expected_size.reset();
          if (!emit(std::move(complete), state.partial_source_offset, first_offset + pos))
            return false;
        }
      }
      return true;
    };
    auto payload_bytes = packet.subspan(payload);
    if (pusi) {
      if (payload_bytes.empty()) {
        result.status = TSSectionStatus::malformed;
        return result;
      }
      const auto pointer = static_cast<std::size_t>(u8(payload_bytes[0]));
      payload_bytes = payload_bytes.subspan(1u);
      if (pointer > payload_bytes.size()) {
        state.partial.clear();
        state.expected_size.reset();
        state.sticky_gap = true;
        result.status = TSSectionStatus::malformed;
        return result;
      }
      const auto section_start_offset = source_offset + payload + 1u + pointer;
      if (!state.partial.empty()) {
        (void)append(payload_bytes.first(pointer), source_offset + payload + 1u, false);
        if (!state.partial.empty()) {
          state.partial.clear();
          state.expected_size.reset();
          state.sticky_gap = true;
          if (status != TSSectionStatus::capacity_exceeded)
            status = TSSectionStatus::gap;
        }
      }
      (void)append(payload_bytes.subspan(pointer), section_start_offset, true);
    } else if (!state.partial.empty()) {
      (void)append(payload_bytes, source_offset + payload, false);
    }
    result.status = status;
    return result;
  } catch (...) {
    result.sections.clear();
    result.status = TSSectionStatus::capacity_exceeded;
    if (active_state) {
      active_state->partial.clear();
      active_state->expected_size.reset();
      active_state->last_payload_cc.reset();
      active_state->has_previous_packet = false;
      active_state->sticky_gap = true;
    }
    return result;
  }
}

TSSectionStatus parse_program_association_section(std::span<const std::byte> section,
                                                  ProgramAssociationSection &out,
                                                  std::size_t max_programs,
                                                  std::size_t max_section_bytes) noexcept {
  try {
    if (section.size() < 12u || section.size() > max_section_bytes || u8(section[0]) != 0x00u ||
        (u8(section[1]) & 0xf0u) != 0xb0u)
      return TSSectionStatus::malformed;
    const auto section_length =
        static_cast<std::size_t>(((u8(section[1]) & 0x0fu) << 8u) | u8(section[2]));
    if (section_length < 9u || section_length + 3u != section.size() || section_length > 1021u ||
        !section_crc_valid(section))
      return TSSectionStatus::malformed;
    const auto version_byte = u8(section[5]);
    if ((version_byte & 0xc0u) != 0xc0u || u8(section[6]) > u8(section[7]) ||
        ((section.size() - 12u) % 4u) != 0u)
      return TSSectionStatus::malformed;
    kirino::analysis::count_work(kirino::analysis::Work::parse);
    ProgramAssociationSection value;
    value.transport_stream_id = u16(section.data() + 3u);
    value.version = static_cast<std::uint8_t>((version_byte >> 1u) & 0x1fu);
    value.current = (version_byte & 1u) != 0;
    value.section_number = u8(section[6]);
    value.last_section_number = u8(section[7]);
    if (!value.current)
      return TSSectionStatus::unsupported;
    const auto entries = (section.size() - 12u) / 4u;
    if (entries > max_programs)
      return TSSectionStatus::capacity_exceeded;
    std::set<std::uint16_t> programs;
    for (std::size_t index = 0; index < entries; ++index) {
      const auto offset = 8u + index * 4u;
      const auto program = u16(section.data() + offset);
      if ((u8(section[offset + 2u]) & 0xe0u) != 0xe0u)
        return TSSectionStatus::malformed;
      const auto pid = static_cast<std::uint16_t>(((u8(section[offset + 2u]) & 0x1fu) << 8u) |
                                                  u8(section[offset + 3u]));
      if (program == 0u)
        continue; // network PID entry, not a service PMT
      if (pid >= 0x1fffu || !programs.insert(program).second)
        return TSSectionStatus::malformed;
      value.programs.emplace_back(program, pid);
    }
    out = std::move(value);
    return TSSectionStatus::accepted;
  } catch (...) {
    out = {};
    return TSSectionStatus::capacity_exceeded;
  }
}

ProgramAssociationCatalog::ProgramAssociationCatalog(std::size_t max_programs,
                                                     std::size_t max_sections)
    : max_programs_(max_programs), max_sections_(max_sections) {}

void ProgramAssociationCatalog::reset() noexcept {
  snapshot_.reset();
  pending_version_.reset();
  pending_transport_stream_id_ = 0;
  pending_last_section_ = 0;
  pending_sections_.clear();
  pending_wire_sections_.clear();
  pending_conflict_ = false;
  committed_wire_sections_.clear();
  ++revision_;
}

TSSectionStatus ProgramAssociationCatalog::ingest(std::span<const std::byte> wire) noexcept {
  try {
    ProgramAssociationSection section;
    const auto parsed = parse_program_association_section(wire, section, max_programs_);
    if (parsed != TSSectionStatus::accepted)
      return parsed;
    if (static_cast<std::size_t>(section.last_section_number) + 1u > max_sections_)
      return TSSectionStatus::capacity_exceeded;
    if (snapshot_ && snapshot_->transport_stream_id == section.transport_stream_id &&
        snapshot_->version == section.version) {
      if (section.last_section_number + 1u != committed_wire_sections_.size() ||
          section.section_number >= committed_wire_sections_.size())
        return TSSectionStatus::conflict;
      const auto &old = committed_wire_sections_[section.section_number];
      return wire.size() == old.size() && std::equal(wire.begin(), wire.end(), old.begin())
                 ? TSSectionStatus::duplicate
                 : TSSectionStatus::conflict;
    }
    const auto is_newer = [](std::uint8_t candidate, std::uint8_t base) {
      const auto delta = static_cast<std::uint8_t>((candidate - base) & 0x1fu);
      return delta != 0u && delta < 16u;
    };
    if (snapshot_ && snapshot_->transport_stream_id == section.transport_stream_id &&
        !is_newer(section.version, snapshot_->version))
      return TSSectionStatus::stale;
    if (pending_version_ && pending_transport_stream_id_ == section.transport_stream_id &&
        *pending_version_ != section.version) {
      if (!is_newer(section.version, *pending_version_))
        return TSSectionStatus::stale;
      pending_version_.reset();
      pending_sections_.clear();
      pending_wire_sections_.clear();
      pending_conflict_ = false;
    }
    if (!pending_version_ || pending_transport_stream_id_ != section.transport_stream_id) {
      const auto count = static_cast<std::size_t>(section.last_section_number) + 1u;
      std::vector<std::optional<ProgramAssociationSection>> sections(count);
      std::vector<std::optional<std::vector<std::byte>>> wires(count);
      pending_version_ = section.version;
      pending_transport_stream_id_ = section.transport_stream_id;
      pending_last_section_ = section.last_section_number;
      pending_sections_ = std::move(sections);
      pending_wire_sections_ = std::move(wires);
      pending_conflict_ = false;
    }
    if (pending_conflict_)
      return TSSectionStatus::conflict;
    if (section.last_section_number != pending_last_section_ ||
        section.section_number >= pending_sections_.size()) {
      pending_conflict_ = true;
      return TSSectionStatus::conflict;
    }
    auto &wire_slot = pending_wire_sections_[section.section_number];
    if (wire_slot) {
      if (wire.size() == wire_slot->size() &&
          std::equal(wire.begin(), wire.end(), wire_slot->begin()))
        return TSSectionStatus::duplicate;
      pending_conflict_ = true;
      return TSSectionStatus::conflict;
    }
    wire_slot.emplace(wire.begin(), wire.end());
    pending_sections_[section.section_number].emplace(std::move(section));
    if (std::any_of(pending_sections_.begin(), pending_sections_.end(),
                    [](const auto &part) { return !part; }))
      return TSSectionStatus::incomplete;
    ProgramAssociationSnapshot next;
    next.transport_stream_id = pending_transport_stream_id_;
    next.version = *pending_version_;
    next.revision = revision_ + 1u;
    std::set<std::uint16_t> program_numbers;
    std::vector<std::vector<std::byte>> committed;
    committed.reserve(pending_wire_sections_.size());
    for (std::size_t index = 0; index < pending_sections_.size(); ++index) {
      for (const auto &entry : pending_sections_[index]->programs) {
        if (next.programs.size() >= max_programs_ || !program_numbers.insert(entry.first).second) {
          pending_conflict_ = true;
          return next.programs.size() >= max_programs_ ? TSSectionStatus::capacity_exceeded
                                                       : TSSectionStatus::conflict;
        }
        next.programs.push_back(entry);
      }
      committed.push_back(*pending_wire_sections_[index]);
    }
    snapshot_ = std::move(next);
    committed_wire_sections_ = std::move(committed);
    ++revision_;
    pending_version_.reset();
    pending_sections_.clear();
    pending_wire_sections_.clear();
    pending_conflict_ = false;
    return TSSectionStatus::accepted;
  } catch (...) {
    return TSSectionStatus::capacity_exceeded;
  }
}

TSSectionStatus parse_program_map_section(std::span<const std::byte> section,
                                          ProgramMapSection &out,
                                          const ProgramMapLimits &limits) noexcept {
  try {
    if (section.size() < 16u || section.size() > limits.max_section_bytes ||
        u8(section[0]) != 0x02u || (u8(section[1]) & 0xf0u) != 0xb0u)
      return TSSectionStatus::malformed;
    const auto section_length =
        static_cast<std::size_t>(((u8(section[1]) & 0x0fu) << 8u) | u8(section[2]));
    if (section_length < 13u || section_length + 3u != section.size() || section_length > 1021u ||
        !section_crc_valid(section))
      return TSSectionStatus::malformed;
    const auto version_byte = u8(section[5]);
    if ((version_byte & 0xc0u) != 0xc0u || u8(section[6]) > u8(section[7]))
      return TSSectionStatus::malformed;
    kirino::analysis::count_work(kirino::analysis::Work::parse);
    ProgramMapSection value;
    value.program_number = u16(section.data() + 3);
    value.version = static_cast<std::uint8_t>((version_byte >> 1u) & 0x1fu);
    value.current = (version_byte & 1u) != 0;
    value.section_number = u8(section[6]);
    value.last_section_number = u8(section[7]);
    if (!value.current)
      return TSSectionStatus::unsupported;
    if ((u8(section[8]) & 0xe0u) != 0xe0u || (u8(section[10]) & 0xf0u) != 0xf0u)
      return TSSectionStatus::malformed;
    value.pcr_pid = static_cast<std::uint16_t>(((u8(section[8]) & 0x1fu) << 8u) | u8(section[9]));
    const auto program_info_length =
        static_cast<std::size_t>(((u8(section[10]) & 0x0fu) << 8u) | u8(section[11]));
    const auto crc_start = section.size() - 4u;
    if (program_info_length > crc_start - 12u)
      return TSSectionStatus::malformed;
    std::size_t program_descriptor_pos = 12u;
    const auto program_descriptor_end = program_descriptor_pos + program_info_length;
    while (program_descriptor_pos < program_descriptor_end) {
      if (program_descriptor_end - program_descriptor_pos < 2u)
        return TSSectionStatus::malformed;
      const auto descriptor_length =
          static_cast<std::size_t>(u8(section[program_descriptor_pos + 1u]));
      program_descriptor_pos += 2u;
      if (descriptor_length > program_descriptor_end - program_descriptor_pos)
        return TSSectionStatus::malformed;
      value.descriptors.push_back(
          {u8(section[program_descriptor_pos - 2]),
           {section.begin() + static_cast<std::ptrdiff_t>(program_descriptor_pos),
            section.begin() +
                static_cast<std::ptrdiff_t>(program_descriptor_pos + descriptor_length)}});
      program_descriptor_pos += descriptor_length;
    }
    std::size_t pos = program_descriptor_end;
    std::set<std::uint16_t> pids;
    std::set<std::uint8_t> component_ids;
    while (pos < crc_start) {
      if (crc_start - pos < 5u || value.components.size() >= limits.max_components)
        return TSSectionStatus::capacity_exceeded;
      ProgramMapComponent component;
      component.stream_type = u8(section[pos]);
      if ((u8(section[pos + 1u]) & 0xe0u) != 0xe0u || (u8(section[pos + 3u]) & 0xf0u) != 0xf0u)
        return TSSectionStatus::malformed;
      component.elementary_pid =
          static_cast<std::uint16_t>(((u8(section[pos + 1]) & 0x1fu) << 8u) | u8(section[pos + 2]));
      const auto info_length =
          static_cast<std::size_t>(((u8(section[pos + 3]) & 0x0fu) << 8u) | u8(section[pos + 4]));
      pos += 5u;
      if (component.elementary_pid == 0x1fffu || info_length > crc_start - pos ||
          info_length > limits.max_descriptor_bytes ||
          !pids.insert(component.elementary_pid).second)
        return TSSectionStatus::malformed;
      const auto end = pos + info_length;
      bool stream_identifier_seen = false;
      while (pos < end) {
        if (end - pos < 2u)
          return TSSectionStatus::malformed;
        const auto tag = u8(section[pos]);
        const auto length = static_cast<std::size_t>(u8(section[pos + 1]));
        pos += 2u;
        if (length > end - pos)
          return TSSectionStatus::malformed;
        component.descriptors.push_back(
            {tag,
             {section.begin() + static_cast<std::ptrdiff_t>(pos),
              section.begin() + static_cast<std::ptrdiff_t>(pos + length)}});
        if (tag == 0xc7u && !component.data_content_info)
          component.data_content_info =
              si::parse_data_content_descriptor(section.subspan(pos, length));
        if (tag == 0x52u) {
          if (length != 1u || stream_identifier_seen ||
              (component.component_id && *component.component_id != u8(section[pos])))
            return TSSectionStatus::malformed;
          stream_identifier_seen = true;
          component.component_id = u8(section[pos]);
        } else if (tag == 0x0au) {
          if (length % 4u)
            return TSSectionStatus::malformed;
          for (size_t i = 0; i < length; i += 4u)
            component.languages.push_back(
                {{char(u8(section[pos + i])), char(u8(section[pos + i + 1])),
                  char(u8(section[pos + i + 2]))},
                 false,
                 u8(section[pos + i + 3])});
        } else if (tag == 0xc4u) {
          kirino::si::Descriptor audio;
          if (component.audio_component_type ||
              !kirino::si::parse_audio_component(section.subspan(pos, length), audio))
            return TSSectionStatus::malformed;
          component.audio_component_type = audio.component_type;
          component.main_component = audio.main_component_flag;
          if (component.component_id && component.component_id != audio.component_tag)
            return TSSectionStatus::malformed;
          component.component_id = audio.component_tag;
          if (audio.language)
            component.languages.push_back(
                {{(*audio.language)[0], (*audio.language)[1], (*audio.language)[2]}, false, 0});
          if (audio.second_language)
            component.languages.push_back(
                {{(*audio.second_language)[0], (*audio.second_language)[1],
                  (*audio.second_language)[2]},
                 true,
                 0});
        } else if (tag == 0xfdu) {
          if (length < 2u || component.data_component_id)
            return TSSectionStatus::malformed;
          component.data_component_id = u16(section.data() + pos);
          if (*component.data_component_id == 0x0008u && length >= 3u)
            component.caption_timing = u8(section[pos + 2u]) & 3u;
          if (*component.data_component_id == 0x0007u || *component.data_component_id == 0x000bu ||
              *component.data_component_id == 0x000cu || *component.data_component_id == 0x000du) {
            AdditionalAribBXMLInfo bxml;
            const auto parsed = parse_additional_bxml(section.subspan(pos + 2u, length - 2u), bxml);
            if (parsed != TSSectionStatus::accepted)
              return parsed;
            component.bxml_info = std::move(bxml);
          }
        }
        pos += length;
      }
      if (component.component_id && !component_ids.insert(*component.component_id).second)
        return TSSectionStatus::malformed;
      value.components.push_back(std::move(component));
    }
    out = std::move(value);
    return TSSectionStatus::accepted;
  } catch (...) {
    out = {};
    return TSSectionStatus::capacity_exceeded;
  }
}

ProgramMapCatalog::ProgramMapCatalog(ProgramMapLimits limits) : limits_(limits) {}

void ProgramMapCatalog::reset() noexcept {
  snapshot_.reset();
  pending_identity_.reset();
  pending_version_.reset();
  pending_last_section_ = 0;
  pending_sections_.clear();
  pending_wire_sections_.clear();
  pending_conflict_ = false;
  committed_wire_sections_.clear();
  ++revision_;
}

TSSectionStatus ProgramMapCatalog::ingest(const ProgramMapIdentity &identity,
                                          std::span<const std::byte> wire) noexcept {
  try {
    if (identity.pmt_pid >= 0x1fffu)
      return TSSectionStatus::malformed;
    ProgramMapSection section;
    const auto parsed = parse_program_map_section(wire, section, limits_);
    if (parsed != TSSectionStatus::accepted)
      return parsed;
    if (section.program_number != identity.service_id ||
        static_cast<std::size_t>(section.last_section_number) + 1u > limits_.max_sections_per_table)
      return section.program_number != identity.service_id ? TSSectionStatus::malformed
                                                           : TSSectionStatus::capacity_exceeded;

    if (snapshot_ && snapshot_->identity == identity && snapshot_->version == section.version) {
      if (section.last_section_number + 1u != committed_wire_sections_.size() ||
          section.section_number >= committed_wire_sections_.size())
        return TSSectionStatus::conflict;
      const auto &old = committed_wire_sections_[section.section_number];
      return std::equal(wire.begin(), wire.end(), old.begin(), old.end())
                 ? TSSectionStatus::duplicate
                 : TSSectionStatus::conflict;
    }
    const auto is_newer = [](std::uint8_t candidate, std::uint8_t base) {
      const auto delta = static_cast<std::uint8_t>((candidate - base) & 0x1fu);
      return delta != 0 && delta < 16;
    };
    if (snapshot_ && snapshot_->identity == identity &&
        !is_newer(section.version, snapshot_->version))
      return TSSectionStatus::stale;
    if (pending_version_ && pending_identity_ && *pending_identity_ == identity &&
        *pending_version_ != section.version) {
      if (!is_newer(section.version, *pending_version_))
        return TSSectionStatus::stale;
      pending_version_.reset();
      pending_sections_.clear();
      pending_wire_sections_.clear();
      pending_conflict_ = false;
    }
    if (!pending_version_ || !pending_identity_ || *pending_identity_ != identity) {
      const auto count = static_cast<std::size_t>(section.last_section_number) + 1u;
      std::vector<std::optional<ProgramMapSection>> sections(count);
      std::vector<std::optional<std::vector<std::byte>>> wires(count);
      pending_identity_ = identity;
      pending_version_ = section.version;
      pending_last_section_ = section.last_section_number;
      pending_sections_ = std::move(sections);
      pending_wire_sections_ = std::move(wires);
      pending_conflict_ = false;
    }
    if (pending_conflict_)
      return TSSectionStatus::conflict;
    if (section.last_section_number != pending_last_section_ ||
        section.section_number >= pending_sections_.size()) {
      pending_conflict_ = true;
      return TSSectionStatus::conflict;
    }
    auto &wire_slot = pending_wire_sections_[section.section_number];
    if (wire_slot) {
      if (wire_slot->size() == wire.size() &&
          std::equal(wire.begin(), wire.end(), wire_slot->begin()))
        return TSSectionStatus::duplicate;
      pending_conflict_ = true;
      return TSSectionStatus::conflict;
    }
    std::vector<std::byte> staged_wire(wire.begin(), wire.end());
    wire_slot.emplace(std::move(staged_wire));
    pending_sections_[section.section_number].emplace(std::move(section));
    if (std::any_of(pending_sections_.begin(), pending_sections_.end(),
                    [](const auto &part) { return !part; }))
      return TSSectionStatus::incomplete;

    ProgramMapSnapshot next;
    next.identity = identity;
    next.version = *pending_version_;
    next.revision = revision_ + 1u;
    next.pcr_pid = pending_sections_.front()->pcr_pid;
    if (std::any_of(pending_sections_.begin(), pending_sections_.end(),
                    [&](const auto &part) { return part->pcr_pid != next.pcr_pid; })) {
      pending_conflict_ = true;
      return TSSectionStatus::conflict;
    }
    std::set<std::uint16_t> elementary_pids;
    std::set<std::uint8_t> component_ids;
    for (auto &part : pending_sections_) {
      for (auto &component : part->components) {
        if (next.components.size() >= limits_.max_components)
          return TSSectionStatus::capacity_exceeded;
        if (!elementary_pids.insert(component.elementary_pid).second ||
            (component.component_id && !component_ids.insert(*component.component_id).second)) {
          pending_conflict_ = true;
          return TSSectionStatus::conflict;
        }
        component.pmt_pid = identity.pmt_pid;
        next.components.push_back(component);
      }
    }
    std::vector<std::vector<std::byte>> committed;
    committed.reserve(pending_wire_sections_.size());
    for (auto &part : pending_wire_sections_)
      committed.push_back(std::move(*part));
    snapshot_ = std::move(next);
    committed_wire_sections_ = std::move(committed);
    ++revision_;
    pending_version_.reset();
    pending_identity_.reset();
    pending_sections_.clear();
    pending_wire_sections_.clear();
    pending_conflict_ = false;
    return TSSectionStatus::accepted;
  } catch (...) {
    return TSSectionStatus::capacity_exceeded;
  }
}

} // namespace kirino::broadcast
