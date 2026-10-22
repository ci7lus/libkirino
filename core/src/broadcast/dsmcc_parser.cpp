// SPDX-License-Identifier: MPL-2.0
#include "dsmcc_parser.hpp"
#include "si/detail/section_crc.hpp"
#include "si/si_work.hpp"
#include <algorithm>
#include <set>

namespace kirino::broadcast {
namespace {
std::uint8_t u8(std::byte v) noexcept { return std::to_integer<std::uint8_t>(v); }

std::uint16_t u16(const std::byte *p) noexcept {
  return static_cast<std::uint16_t>((u8(p[0]) << 8u) | u8(p[1]));
}

std::uint32_t u32(const std::byte *p) noexcept {
  return (static_cast<std::uint32_t>(u8(p[0])) << 24u) |
         (static_cast<std::uint32_t>(u8(p[1])) << 16u) |
         (static_cast<std::uint32_t>(u8(p[2])) << 8u) | u8(p[3]);
}

// TransportContext.data_event_id is the PMT's reception expectation. ARIB
// defines 0x0f there as accepting any data event; it must not rewrite or
// weaken the exact IDs carried by DII, DDB, or ES observations.
bool matches_expected_data_event_id(std::optional<std::uint8_t> expected,
                                    std::uint8_t observed) noexcept {
  return !expected || *expected == 0x0fu || *expected == observed;
}

bool parse_return_to_entry(std::span<const std::byte> data, std::optional<bool> &flag) {
  std::size_t pos = 0;
  while (pos < data.size()) {
    if (data.size() - pos < 2u)
      return false;
    const auto tag = u8(data[pos++]);
    const auto length = static_cast<std::size_t>(u8(data[pos++]));
    if (length > data.size() - pos)
      return false;
    if (tag == 0xf0u) {
      if (length != 1u || flag)
        return false;
      flag = (u8(data[pos]) & 0x80u) != 0;
    }
    pos += length;
  }
  return true;
}

CarouselCapacityEvidence capacity_evidence(std::size_t observed, std::size_t projected,
                                           std::size_t limit) noexcept {
  return {static_cast<std::uint64_t>(observed), static_cast<std::uint64_t>(projected),
          static_cast<std::uint64_t>(limit)};
}

std::size_t saturated_add(std::size_t lhs, std::size_t rhs) noexcept {
  return rhs > std::numeric_limits<std::size_t>::max() - lhs
             ? std::numeric_limits<std::size_t>::max()
             : lhs + rhs;
}

} // namespace

bool parse_module_descriptors(std::span<const std::byte> data, std::uint8_t &compression,
                              std::optional<std::uint32_t> &original_size,
                              std::optional<std::string> *type, std::optional<std::string> *name) {
  std::size_t pos = 0;
  while (pos < data.size()) {
    if (data.size() - pos < 2u)
      return false;
    const auto tag = u8(data[pos++]);
    const auto length = u8(data[pos++]);
    if (length > data.size() - pos)
      return false;
    if (tag == 0xc2) {
      if (length != 5 || original_size)
        return false;
      compression = u8(data[pos]);
      original_size = u32(data.data() + pos + 1u);
    }
    if ((tag == 0x01 && type) || (tag == 0x02 && name)) {
      auto &target = tag == 0x01 ? *type : *name;
      if (target)
        return false;
      std::string value;
      value.reserve(length);
      for (std::size_t i = 0; i < length; ++i)
        value.push_back(static_cast<char>(u8(data[pos + i])));
      target = std::move(value);
    }
    pos += length;
  }
  return true;
}

CarouselStatus parse_ts_dsmcc_section(std::span<const std::byte> section,
                                      const TransportContext &context, ParsedCarouselMessage &out,
                                      const CarouselLimits &limits,
                                      PayloadOwnership ownership) noexcept {
  kirino::analysis::count_work(kirino::analysis::Work::parse);
  out = {};
  try {
    const auto capacity = [&out](CarouselDiagnosticReason reason, std::size_t observed = 0,
                                 std::size_t projected = 0, std::size_t limit = 0) noexcept {
      out.diagnostic_reason = reason;
      if (limit != 0 || observed != 0 || projected != 0)
        out.capacity_evidence = capacity_evidence(observed, projected, limit);
      return CarouselStatus::capacity_exceeded;
    };
    if (section.size() > limits.max_working_bytes)
      return capacity(CarouselDiagnosticReason::working_byte_limit, 0, section.size(),
                      limits.max_working_bytes);
    if (section.size() < 12 || section.size() > limits.max_section_bytes)
      return CarouselStatus::malformed;
    const auto table = u8(section[0]);
    // ES has only the 8-byte section header plus CRC when its descriptor loop
    // is empty. DII/DDB still require the existing DSM-CC message prefix.
    if (table != 0x3d && section.size() < 16)
      return CarouselStatus::malformed;
    if (table != 0x3b && table != 0x3c && table != 0x3d)
      return CarouselStatus::unsupported;
    if ((u8(section[1]) & 0xf0u) != 0xb0u)
      return CarouselStatus::malformed;
    const auto section_length =
        static_cast<std::size_t>(((u8(section[1]) & 0x0fu) << 8u) | u8(section[2]));
    if (section_length + 3u != section.size() || section_length > 4093u)
      return CarouselStatus::malformed;
    if (!section_crc_valid(section))
      return CarouselStatus::crc_mismatch;
    const auto table_id_extension = u16(section.data() + 3);
    const auto section_version = static_cast<std::uint8_t>((u8(section[5]) >> 1u) & 0x1fu);
    const bool current_next = (u8(section[5]) & 1u) != 0;
    const auto section_number = u8(section[6]);
    const auto last_section_number = u8(section[7]);
    const auto crc_start = section.size() - 4u;
    if (table == 0x3d) {
      if (!current_next || section_number > last_section_number || crc_start < 8u)
        return CarouselStatus::malformed;
      const auto event_header = u16(section.data() + 3);
      const auto data_event_id = static_cast<std::uint8_t>(event_header >> 12u);
      const auto section_group = static_cast<std::uint16_t>(event_header & 0x0fffu);
      if (!matches_expected_data_event_id(context.data_event_id, data_event_id)) {
        out.diagnostic_reason = CarouselDiagnosticReason::data_event_id_mismatch;
        return CarouselStatus::conflict;
      }
      std::size_t event_count = 0, reference_count = 0, event_owned_bytes = 0;
      for (std::size_t scan = 8u; scan < crc_start;) {
        if (crc_start - scan < 2u)
          return CarouselStatus::malformed;
        const auto tag = u8(section[scan]);
        const auto length = static_cast<std::size_t>(u8(section[scan + 1]));
        if (length > crc_start - scan - 2u)
          return CarouselStatus::malformed;
        if (tag == 0x40) {
          ++event_count;
          const auto descriptor_size = length + 2u;
          // Known time modes own their five native time bytes; an
          // unknown mode owns the full descriptor so no raw selector
          // or reserved bits are lost.
          const auto mode = descriptor_size > 4u ? u8(section[scan + 4u]) : 0xffu;
          const auto raw_time_bytes = mode <= 0x03u || mode == 0x05u ? 5u : descriptor_size;
          if (raw_time_bytes > std::numeric_limits<std::size_t>::max() - event_owned_bytes)
            return capacity(CarouselDiagnosticReason::working_byte_limit);
          event_owned_bytes += raw_time_bytes;
          // The parser copies the private_data tail as an owned vector.
          const auto private_data_start = (mode <= 0x03u || mode == 0x05u) ? 13u : 8u;
          if (descriptor_size > private_data_start) {
            const auto payload_bytes = descriptor_size - private_data_start;
            if (payload_bytes > std::numeric_limits<std::size_t>::max() - event_owned_bytes)
              return capacity(CarouselDiagnosticReason::working_byte_limit);
            event_owned_bytes += payload_bytes;
          }
        } else if (tag == 0x17)
          ++reference_count;
        scan += length + 2u;
      }
      if (section.size() > limits.max_working_bytes / 2u)
        return capacity(CarouselDiagnosticReason::working_byte_limit, 0, section.size() * 2u,
                        limits.max_working_bytes);
      const auto metadata_budget = limits.max_working_bytes - section.size() * 2u;
      if (event_count > metadata_budget / sizeof(SemanticEvent))
        return capacity(CarouselDiagnosticReason::working_byte_limit, 0,
                        event_count * sizeof(SemanticEvent), metadata_budget);
      auto owned_metadata = event_count * sizeof(SemanticEvent);
      if (reference_count > (metadata_budget - std::min(metadata_budget, owned_metadata)) /
                                sizeof(NPTReferenceObservation))
        return capacity(
            CarouselDiagnosticReason::working_byte_limit, owned_metadata,
            saturated_add(owned_metadata, reference_count * sizeof(NPTReferenceObservation)),
            metadata_budget);
      owned_metadata += reference_count * sizeof(NPTReferenceObservation);
      if (event_owned_bytes > metadata_budget - std::min(metadata_budget, owned_metadata))
        return capacity(CarouselDiagnosticReason::working_byte_limit, owned_metadata,
                        saturated_add(owned_metadata, event_owned_bytes), metadata_budget);
      out.events.reserve(event_count);
      out.npt_references.reserve(reference_count);
      std::size_t pos = 8u;
      std::uint16_t descriptor_ordinal = 0;
      while (pos < crc_start) {
        if (crc_start - pos < 2u)
          return CarouselStatus::malformed;
        const auto tag = u8(section[pos]);
        const auto length = static_cast<std::size_t>(u8(section[pos + 1]));
        if (length > crc_start - pos - 2u)
          return CarouselStatus::malformed;
        const auto descriptor = section.subspan(pos, length + 2u);
        if (tag == 0x40) {
          SemanticEvent event;
          const auto parsed = parse_general_event_descriptor(descriptor, 0, data_event_id, event);
          if (parsed != CarouselStatus::accepted) {
            if (parsed == CarouselStatus::capacity_exceeded)
              out.diagnostic_reason = CarouselDiagnosticReason::working_byte_limit;
            return parsed;
          }
          if (event.group_id != section_group) {
            out.diagnostic_reason = CarouselDiagnosticReason::conflict;
            return CarouselStatus::conflict;
          }
          event.descriptor_ordinal = descriptor_ordinal;
          out.events.push_back(std::move(event));
        } else if (tag == 0x17) {
          if (length != 18)
            return CarouselStatus::malformed;
          const auto *v = descriptor.data() + 2;
          NPTReferenceObservation ref;
          ref.data_event_id = data_event_id;
          ref.group_id = section_group;
          ref.section_version = section_version;
          ref.post_discontinuity = (u8(v[0]) & 0x80u) != 0;
          ref.content_id = static_cast<std::uint8_t>(u8(v[0]) & 0x7fu);
          ref.stc_reference_90khz = (static_cast<std::uint64_t>(u8(v[1]) & 1u) << 32u) |
                                    (static_cast<std::uint64_t>(u8(v[2])) << 24u) |
                                    (static_cast<std::uint64_t>(u8(v[3])) << 16u) |
                                    (static_cast<std::uint64_t>(u8(v[4])) << 8u) | u8(v[5]);
          const std::uint64_t raw_npt = (static_cast<std::uint64_t>(u8(v[9]) & 1u) << 32u) |
                                        (static_cast<std::uint64_t>(u8(v[10])) << 24u) |
                                        (static_cast<std::uint64_t>(u8(v[11])) << 16u) |
                                        (static_cast<std::uint64_t>(u8(v[12])) << 8u) | u8(v[13]);
          ref.npt_reference = (raw_npt & (1ull << 32u))
                                  ? static_cast<std::int64_t>(raw_npt | 0xfffffffe00000000ull)
                                  : static_cast<std::int64_t>(raw_npt);
          ref.scale_numerator = static_cast<std::int16_t>(u16(v + 14));
          ref.scale_denominator = static_cast<std::int16_t>(u16(v + 16));
          ref.descriptor_ordinal = descriptor_ordinal;
          out.npt_references.push_back(ref);
        }
        pos += length + 2u;
        if (descriptor_ordinal != std::numeric_limits<std::uint16_t>::max())
          ++descriptor_ordinal;
      }
      out.section_version = section_version;
      out.current_next = current_next;
      out.section_number = section_number;
      out.last_section_number = last_section_number;
      out.data_event_id = data_event_id;
      out.table_id_extension = section_group;
      out.kind = CarouselMessageKind::es;
      return CarouselStatus::accepted;
    }
    if (section.size() < 23)
      return CarouselStatus::malformed;
    const auto p = section.data() + 8;
    if (u8(p[0]) != 0x11 || u8(p[1]) != 0x03)
      return CarouselStatus::malformed;
    const auto message_id = u16(p + 2);
    const auto adaptation_length = static_cast<std::size_t>(u8(p[9]));
    const auto message_length = static_cast<std::size_t>(u16(p + 10));
    const std::size_t payload_start = 8u + 12u + adaptation_length;
    const std::size_t message_end = 8u + 12u + message_length;
    if (message_end != crc_start || payload_start > message_end ||
        message_length < adaptation_length)
      return CarouselStatus::malformed;
    if (adaptation_length && adaptation_length < 1u)
      return CarouselStatus::malformed;
    const auto body = section.subspan(payload_start, message_end - payload_start);
    if (message_id == 0x1002 && table == 0x3b) {
      if (!current_next || section_number != 0 || last_section_number != 0 || section_version != 0)
        return CarouselStatus::malformed;
      if (body.size() < 22)
        return CarouselStatus::malformed;
      DownloadInfo dii;
      dii.transaction_id = u32(p + 4);
      dii.table_id_extension = table_id_extension;
      if (table_id_extension != static_cast<std::uint16_t>(dii.transaction_id)) {
        out.diagnostic_reason = CarouselDiagnosticReason::transaction_mismatch;
        return CarouselStatus::conflict;
      }
      dii.download_id = u32(body.data());
      dii.data_event_id = static_cast<std::uint8_t>(dii.download_id >> 28u);
      if (!matches_expected_data_event_id(context.data_event_id, dii.data_event_id)) {
        out.diagnostic_reason = CarouselDiagnosticReason::data_event_id_mismatch;
        return CarouselStatus::conflict;
      }
      dii.block_size = u16(body.data() + 4);
      if (!dii.block_size)
        return CarouselStatus::malformed;
      std::size_t pos = 16; // fixed fields, then compatibility descriptor length
      if (body.size() < pos + 2)
        return CarouselStatus::malformed;
      const auto compatibility_length = static_cast<std::size_t>(u16(body.data() + 16));
      if (compatibility_length > body.size() - pos - 2u)
        return CarouselStatus::malformed;
      pos += 2u + compatibility_length;
      if (body.size() - pos < 2u)
        return CarouselStatus::malformed;
      const auto count = static_cast<std::size_t>(u16(body.data() + pos));
      pos += 2;
      if (count > limits.max_modules)
        return capacity(CarouselDiagnosticReason::module_count_limit, 0, count, limits.max_modules);
      // The section copy and parser staging are temporary work; the roster
      // records themselves use a separate bounded metadata allowance.
      const auto parser_work = section.size() * 2u + sizeof(DownloadInfo);
      if (parser_work > limits.max_working_bytes)
        return capacity(CarouselDiagnosticReason::working_byte_limit, 0, parser_work,
                        limits.max_working_bytes);
      const auto fixed_roster_metadata = section.size() * 2u + sizeof(DownloadInfo);
      const auto per_module_cost = sizeof(ModuleInfo) + 64u;
      if (fixed_roster_metadata > limits.max_roster_metadata_bytes ||
          count > (limits.max_roster_metadata_bytes -
                   std::min(fixed_roster_metadata, limits.max_roster_metadata_bytes)) /
                      per_module_cost)
        return capacity(CarouselDiagnosticReason::roster_metadata_limit, fixed_roster_metadata,
                        saturated_add(fixed_roster_metadata, count * per_module_cost),
                        limits.max_roster_metadata_bytes);
      dii.modules.reserve(count);
      std::set<std::uint16_t> ids;
      for (std::size_t i = 0; i < count; ++i) {
        if (body.size() - pos < 8u)
          return CarouselStatus::malformed;
        ModuleInfo module;
        module.module_id = u16(body.data() + pos);
        module.module_size = u32(body.data() + pos + 2);
        module.module_version = u8(body[pos + 6]);
        const auto info_length = static_cast<std::size_t>(u8(body[pos + 7]));
        pos += 8;
        if (info_length > body.size() - pos || !ids.insert(module.module_id).second)
          return CarouselStatus::malformed;
        module.descriptor_bytes.assign(body.begin() + static_cast<std::ptrdiff_t>(pos),
                                       body.begin() +
                                           static_cast<std::ptrdiff_t>(pos + info_length));
        pos += info_length;
        dii.modules.push_back(std::move(module));
      }
      if (body.size() - pos < 2u)
        return CarouselStatus::malformed;
      const auto private_len = static_cast<std::size_t>(u16(body.data() + pos));
      pos += 2;
      if (private_len != body.size() - pos)
        return CarouselStatus::malformed;
      dii.private_descriptor_bytes.assign(body.begin() + static_cast<std::ptrdiff_t>(pos),
                                          body.end());
      if (!parse_return_to_entry(dii.private_descriptor_bytes, dii.return_to_entry_flag))
        return CarouselStatus::malformed;
      out.table_id_extension = table_id_extension;
      out.section_version = section_version;
      out.current_next = current_next;
      out.section_number = section_number;
      out.last_section_number = last_section_number;
      out.kind = CarouselMessageKind::dii;
      out.dii = std::move(dii);
      return CarouselStatus::accepted;
    }
    if (message_id == 0x1003 && table == 0x3c) {
      if (!current_next)
        return CarouselStatus::malformed;
      if (body.size() < 7)
        return CarouselStatus::malformed;
      DownloadBlock ddb;
      ddb.table_id_extension = table_id_extension;
      ddb.table_version = section_version;
      ddb.section_number = section_number;
      ddb.last_section_number = last_section_number;
      ddb.download_id = u32(p + 4);
      ddb.module_id = u16(body.data());
      ddb.module_version = u8(body[2]);
      ddb.block_number = u16(body.data() + 4);
      if (table_id_extension != ddb.module_id || section_version != (ddb.module_version & 0x1fu) ||
          section_number != static_cast<std::uint8_t>(ddb.block_number)) {
        out.diagnostic_reason = CarouselDiagnosticReason::block_sequence_mismatch;
        return CarouselStatus::conflict;
      }
      if (ownership == PayloadOwnership::borrowed)
        ddb.payload = body.subspan(6);
      else {
        ddb.payload = std::vector<std::byte>(body.begin() + 6, body.end());
        kirino::analysis::count_work(kirino::analysis::Work::raw_copy);
      }
      if (ddb.bytes().empty())
        return CarouselStatus::malformed;
      out.table_id_extension = table_id_extension;
      out.section_version = section_version;
      out.current_next = current_next;
      out.section_number = section_number;
      out.last_section_number = last_section_number;
      out.kind = CarouselMessageKind::ddb;
      out.ddb = std::move(ddb);
      return CarouselStatus::accepted;
    }
    (void)context;
    return CarouselStatus::unsupported;
  } catch (...) {
    out = {};
    out.diagnostic_reason = CarouselDiagnosticReason::capacity_exceeded;
    return CarouselStatus::capacity_exceeded;
  }
}

CarouselStatus parse_general_event_descriptor(std::span<const std::byte> d,
                                              std::uint8_t component_id, std::uint8_t data_event_id,
                                              SemanticEvent &out) noexcept {
  try {
    if (d.size() < 8 || u8(d[0]) != 0x40 || static_cast<std::size_t>(u8(d[1])) + 2u != d.size())
      return CarouselStatus::malformed;
    const auto group = static_cast<std::uint16_t>((u8(d[2]) << 4u) | (u8(d[3]) >> 4u));
    const auto mode = u8(d[4]);
    SemanticEvent value;
    value.component_id = component_id;
    value.data_event_id = data_event_id;
    value.group_id = group;
    value.raw_time_mode = mode;
    std::size_t pos = 5;
    const auto bcd = [](std::uint8_t value) noexcept {
      return (value >> 4u) <= 9u && (value & 0x0fu) <= 9u;
    };
    if (mode == 0x00) {
      value.time_kind = EventTimeKind::immediate;
      pos += 5;
    } else if (mode == 0x01 || mode == 0x05) {
      if (d.size() < pos + 5 + 3)
        return CarouselStatus::malformed;
      const auto hour = u8(d[pos + 2]);
      const auto minute = u8(d[pos + 3]);
      const auto second = u8(d[pos + 4]);
      if (!bcd(hour) || !bcd(minute) || !bcd(second) || (hour >> 4u) > 2u ||
          ((hour >> 4u) == 2u && (hour & 0x0fu) > 3u) || (minute >> 4u) > 5u || (second >> 4u) > 5u)
        return CarouselStatus::malformed;
      value.time_kind = EventTimeKind::utc_jst_mjd;
      for (int i = 0; i < 5; ++i)
        value.raw_time_value = (value.raw_time_value << 8u) | u8(d[pos++]);
    } else if (mode == 0x02) {
      if (d.size() < pos + 5 + 3)
        return CarouselStatus::malformed;
      value.time_kind = EventTimeKind::npt;
      value.raw_time_value = (static_cast<std::uint64_t>(u8(d[pos]) & 1u) << 32u) |
                             (static_cast<std::uint64_t>(u8(d[pos + 1])) << 24u) |
                             (static_cast<std::uint64_t>(u8(d[pos + 2])) << 16u) |
                             (static_cast<std::uint64_t>(u8(d[pos + 3])) << 8u) | u8(d[pos + 4]);
      pos += 5;
    } else if (mode == 0x03) {
      if (d.size() < pos + 5 + 3)
        return CarouselStatus::malformed;
      value.time_kind = EventTimeKind::relative;
      std::uint64_t wire = 0;
      for (int i = 0; i < 5; ++i)
        wire = (wire << 8u) | u8(d[pos++]);
      value.raw_time_value = wire & 0x0fffffffffull;
      const auto hour = static_cast<std::uint8_t>((value.raw_time_value >> 28u) & 0xffu);
      const auto minute = static_cast<std::uint8_t>((value.raw_time_value >> 20u) & 0xffu);
      const auto second = static_cast<std::uint8_t>((value.raw_time_value >> 12u) & 0xffu);
      const auto millisecond = static_cast<std::uint16_t>(value.raw_time_value & 0xfffu);
      if (!bcd(hour) || !bcd(minute) || !bcd(second) || (minute >> 4u) > 5u ||
          (second >> 4u) > 5u || (millisecond >> 8u) > 9u || ((millisecond >> 4u) & 0x0fu) > 9u ||
          (millisecond & 0x0fu) > 9u)
        return CarouselStatus::malformed;
    } else {
      value.time_kind = EventTimeKind::unknown;
      value.raw_time_descriptor.assign(d.begin(), d.end());
    }
    if (d.size() < pos + 3)
      return CarouselStatus::malformed;
    // For known modes this is the exact five-byte native time field,
    // including reserved bits. Unknown modes retain the whole descriptor.
    if (mode <= 0x03u || mode == 0x05u)
      value.raw_time_descriptor.assign(d.begin() + 5, d.begin() + 10);
    value.message_type = u8(d[pos++]);
    value.message_id = u16(d.data() + pos);
    pos += 2;
    value.private_data.assign(d.begin() + static_cast<std::ptrdiff_t>(pos), d.end());
    out = std::move(value);
    return CarouselStatus::accepted;
  } catch (...) {
    out = {};
    return CarouselStatus::capacity_exceeded;
  }
}

ParseResult parse_dsmcc(std::span<const std::byte> section, const ComponentContext &context,
                        const CarouselLimits &limits, PayloadOwnership ownership) {
  ParseResult result;
  result.context = context;
  result.wire_size = section.size();
  result.table_id = section.empty() ? 0 : std::to_integer<uint8_t>(section[0]);
  result.status = parse_ts_dsmcc_section(section, context, result.message, limits, ownership);
  return result;
}
} // namespace kirino::broadcast
