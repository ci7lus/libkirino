// SPDX-License-Identifier: MPL-2.0
#include "annex_b.hpp"
#include "dvr/access_unit.hpp"
#include "mmt/initialization.hpp"
#include <algorithm>
#include <numeric>
#include <ranges>

namespace kirino::media_reader {
namespace {
using Bytes = std::span<const uint8_t>;
constexpr size_t max_nals = 1024;
constexpr size_t max_parameter_sets = 64;
constexpr size_t max_configuration_bytes = 1024 * 1024;
constexpr std::array<uint8_t, 3> start_code{0, 0, 1};

struct Nal {
  Bytes bytes;
  unsigned type;
};

unsigned nal_type(bool hevc, uint8_t header) { return hevc ? (header >> 1) & 63 : header & 31; }

bool hevc_irap(unsigned type) { return type >= 16 && type <= 21; }

struct AnnexB {
  std::vector<Nal> units;
  size_t length_prefixed_size = 0;
  std::optional<unsigned> picture_type;
  std::optional<uint32_t> avc_pps;
  bool reference = false;
};

KirinoStatus inspect_annex_b(Bytes bytes, bool hevc, AnnexB &result) {
  const auto find_start = [&](auto from) {
    return std::search(from, bytes.end(), start_code.begin(), start_code.end());
  };
  auto start = find_start(bytes.begin());
  if (start == bytes.end() ||
      std::ranges::any_of(bytes.begin(), start, [](uint8_t b) { return b != 0; }))
    return KIRINO_INVALID_DATA;

  unsigned temporal_id_plus1 = 0;
  while (start != bytes.end()) {
    const auto begin = start + start_code.size();
    start = find_start(begin);
    auto end = start;
    while (end != begin && end[-1] == 0)
      --end;
    const Bytes nal(begin, end);
    if (nal.size() < (hevc ? 2u : 1u) || (nal[0] & 0x80))
      return KIRINO_INVALID_DATA;

    const auto type = nal_type(hevc, nal.front());
    const bool vcl = hevc ? type < 32 : type == 1 || type == 5;
    bool reference;
    if (hevc) {
      const unsigned temporal = nal[1] & 7;
      if (!temporal || ((type == 32 || type == 33 || hevc_irap(type)) && temporal != 1))
        return KIRINO_INVALID_DATA;
      if ((nal[0] & 1) || (nal[1] >> 3) || (vcl && type > 9 && !hevc_irap(type)) || type > 40)
        return KIRINO_UNSUPPORTED;
      if (type >= 32 && type <= 34 && result.picture_type)
        return KIRINO_INVALID_DATA;
      if (vcl) {
        if (nal.size() < 3 || bool(nal[2] & 0x80) == result.picture_type.has_value() ||
            (result.picture_type && temporal_id_plus1 != temporal))
          return KIRINO_INVALID_DATA;
        temporal_id_plus1 = temporal;
      }
      reference = hevc_irap(type) || (type & 1);
    } else {
      if (type != 1 && type != 5 && (type < 6 || type > 12))
        return KIRINO_UNSUPPORTED;
      reference = (nal[0] & 0x60) != 0;
      if (((type == 5 || type == 7 || type == 8) && !reference) ||
          ((type == 6 || (type >= 9 && type <= 12)) && reference) ||
          ((type == 7 || type == 8) && result.picture_type))
        return KIRINO_INVALID_DATA;
      if (vcl) {
        const auto pps = dvr::avc_slice_pps_id(nal);
        if (!pps || (result.avc_pps && result.avc_pps != pps))
          return KIRINO_INVALID_DATA;
        result.avc_pps = pps;
      }
    }
    if (vcl) {
      if (result.picture_type && (*result.picture_type != type || result.reference != reference))
        return KIRINO_INVALID_DATA;
      result.picture_type = type;
      result.reference = reference;
    }
    if (result.units.size() == max_nals || nal.size() > UINT32_MAX)
      return KIRINO_LIMIT;
    result.length_prefixed_size += sizeof(uint32_t) + nal.size();
    result.units.push_back({nal, type});
  }
  return KIRINO_OK;
}

KirinoStatus read_hevc_irap_parameters(Bytes bytes, std::vector<std::vector<uint8_t>> &sets) {
  mmt::Budget budget;
  const auto result =
      mmt::verify_hevc_header_references(budget, bytes, mmt::AccessUnitExtent::complete);
  using Reason = mmt::HEVCHeaderVerificationReason;
  switch (result.reason) {
  case Reason::acquired:
    break;
  case Reason::limit:
  case Reason::deadline:
    return KIRINO_LIMIT;
  case Reason::cancelled:
    return KIRINO_CANCELLED;
  case Reason::no_memory:
    return KIRINO_NO_MEMORY;
  case Reason::unsupported_profile:
  case Reason::dependency_unavailable:
    return KIRINO_UNSUPPORTED;
  case Reason::invalid_syntax:
  case Reason::incomplete_access_unit:
    return KIRINO_INVALID_DATA;
  }

  const auto &headers = result.references->headers;
  const auto slice = std::ranges::find_if(headers, &mmt::HEVCHeaderFact::first_slice);
  if (slice == headers.end())
    return KIRINO_INVALID_DATA;
  const auto available = std::ranges::subrange(headers.begin(), slice) | std::views::reverse;
  const auto parameter = [&](uint8_t type, uint8_t id) -> const mmt::HEVCHeaderFact * {
    const auto found = std::ranges::find_if(
        available, [&](const auto &header) { return header.nal_type == type && header.id == id; });
    return found == available.end() ? nullptr : &*found;
  };
  const auto *pps = parameter(34, slice->reference_id);
  const auto *sps = pps ? parameter(33, pps->reference_id) : nullptr;
  const auto *vps = sps ? parameter(32, sps->reference_id) : nullptr;
  if (!vps)
    return KIRINO_INVALID_DATA;
  if (vps->size + sps->size + pps->size > max_configuration_bytes)
    return KIRINO_LIMIT;
  sets.clear();
  for (const auto *header : {vps, sps, pps}) {
    const auto nal = bytes.subspan(header->au_offset, header->size);
    sets.emplace_back(nal.begin(), nal.end());
  }
  return KIRINO_OK;
}

KirinoStatus read_hevc_parameter_sets(const AnnexB &source,
                                      std::vector<std::vector<uint8_t>> &sets) {
  size_t total_bytes = 0;
  for (unsigned type = 32; type <= 34; ++type) {
    const auto first = sets.size();
    for (const auto &nal : source.units) {
      if (nal.type != type)
        continue;
      if (nal.bytes.size() > max_configuration_bytes - total_bytes ||
          sets.size() == max_parameter_sets)
        return KIRINO_LIMIT;
      if (nal.bytes.size() <= 2)
        return KIRINO_INVALID_DATA;
      sets.emplace_back(nal.bytes.begin(), nal.bytes.end());
      total_bytes += nal.bytes.size();
    }
    if (sets.size() == first)
      return KIRINO_INVALID_DATA;
  }
  return KIRINO_OK;
}

std::optional<uint32_t> hevc_pps_id(Bytes nal) {
  dvr::BitReader bits(nal.subspan(2));
  const auto id = bits.ue(), sequence = bits.ue();
  return id && *id < 64 && sequence && *sequence < 16 ? id : std::nullopt;
}

bool has_hevc_irap_pps(const AnnexB &access_unit, const std::vector<std::vector<uint8_t>> &sets) {
  const auto slice =
      std::ranges::find_if(access_unit.units, [](const Nal &nal) { return hevc_irap(nal.type); });
  if (slice == access_unit.units.end())
    return false;
  dvr::BitReader bits(slice->bytes.subspan(2));
  if (!bits.skip(2))
    return false;
  const auto id = bits.ue();
  return id && *id < 64 &&
         std::ranges::any_of(
             sets,
             [&](const auto &set) {
               return nal_type(true, set.front()) == 34 && hevc_pps_id(set) == id;
             });
}

bool has_hevc_parameter_set(const std::vector<std::vector<uint8_t>> &sets, const Nal &nal) {
  // HEVC permits a repeated PPS to carry a different TemporalId.
  return std::ranges::any_of(sets, [&](const auto &set) {
    return nal_type(true, set.front()) == nal.type &&
           std::ranges::equal(nal.bytes.subspan(2), Bytes(set).subspan(2));
  });
}

KirinoStatus update_hevc_parameter_sets(const AnnexB &access_unit,
                                        std::vector<std::vector<uint8_t>> &sets, bool &changed) {
  for (const auto &nal : access_unit.units) {
    if (nal.type < 32 || nal.type > 34)
      continue;
    if (nal.bytes.size() <= 2)
      return KIRINO_INVALID_DATA;
    if (has_hevc_parameter_set(sets, nal))
      continue;
    if (nal.type != 34)
      return KIRINO_UNSUPPORTED;
    const auto id = hevc_pps_id(nal.bytes);
    if (!id)
      return KIRINO_INVALID_DATA;
    auto previous = std::ranges::find_if(sets, [&](const auto &set) {
      return nal_type(true, set.front()) == 34 && hevc_pps_id(set) == id;
    });
    const auto total_bytes =
        std::accumulate(sets.begin(), sets.end(), size_t(0),
                        [](size_t total, const auto &set) { return total + set.size(); });
    const auto retained = total_bytes - (previous == sets.end() ? 0 : previous->size());
    if (nal.bytes.size() > max_configuration_bytes - retained)
      return KIRINO_LIMIT;
    if (previous == sets.end()) {
      if (sets.size() == max_parameter_sets)
        return KIRINO_LIMIT;
      sets.emplace_back(nal.bytes.begin(), nal.bytes.end());
    } else {
      previous->assign(nal.bytes.begin(), nal.bytes.end());
    }
    changed = true;
  }
  return KIRINO_OK;
}

KirinoStatus select_avc_parameters(const AnnexB &access_unit, const AnnexB &configuration,
                                   std::vector<std::vector<uint8_t>> &sets, bool &changed) {
  std::array<Bytes, 32> sequences;
  std::array<bool, 32> sequence_in_band{};
  Bytes picture;
  bool picture_in_band = false;
  uint32_t sequence_id = 0;
  const auto picture_id = *access_unit.avc_pps;
  if (!sets.empty()) {
    const auto retained = dvr::avc_pps_reference(sets[1]);
    sequences[retained->sequence_id] = sets[0];
    if (picture_id == retained->id) {
      sequence_id = retained->sequence_id;
      picture = sets[1];
    }
  }

  // In-band definitions before the first slice take precedence over the run configuration.
  for (const auto *source : {&configuration, &access_unit}) {
    for (const auto &nal : source->units) {
      if (nal.type == 7) {
        const auto id = dvr::avc_sps_id(nal.bytes);
        if (!id)
          return KIRINO_INVALID_DATA;
        sequences[*id] = nal.bytes;
        sequence_in_band[*id] = source == &access_unit;
      } else if (nal.type == 8) {
        const auto pps = dvr::avc_pps_reference(nal.bytes);
        if (!pps)
          return KIRINO_INVALID_DATA;
        if (pps->id == picture_id) {
          sequence_id = pps->sequence_id;
          picture = nal.bytes;
          picture_in_band = source == &access_unit;
        }
      }
    }
  }
  const auto sequence = sequences[sequence_id];
  if (picture.empty() || sequence.empty())
    return sets.empty() ? KIRINO_INVALID_DATA : KIRINO_UNSUPPORTED;
  if (!sets.empty()) {
    const bool stable = std::ranges::equal(sequence.subspan(1), Bytes(sets[0]).subspan(1)) &&
                        std::ranges::equal(picture.subspan(1), Bytes(sets[1]).subspan(1));
    if (stable)
      return KIRINO_OK;
    if (access_unit.picture_type != 5 || !picture_in_band || !sequence_in_band[sequence_id])
      return KIRINO_UNSUPPORTED;
  }
  if (sequence.size() + picture.size() > max_configuration_bytes)
    return KIRINO_LIMIT;
  sets.clear();
  sets.emplace_back(sequence.begin(), sequence.end());
  sets.emplace_back(picture.begin(), picture.end());
  changed = true;
  return KIRINO_OK;
}

OSStatus make_format(bool hevc, const std::vector<std::vector<uint8_t>> &sets,
                     CMFormatDescriptionRef *format) {
  std::array<const uint8_t *, max_parameter_sets> pointers;
  std::array<size_t, max_parameter_sets> sizes;
  for (size_t i = 0; i < sets.size(); ++i) {
    pointers[i] = sets[i].data();
    sizes[i] = sets[i].size();
  }
  return hevc
             ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                   kCFAllocatorDefault, sets.size(), pointers.data(), sizes.data(),
                   sizeof(uint32_t), nullptr, format)
             : CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, sets.size(),
                                                                   pointers.data(), sizes.data(),
                                                                   sizeof(uint32_t), format);
}
} // namespace

KirinoStatus AnnexBVideo::convert(Bytes run_config, Bytes bytes, int64_t pts, size_t available,
                                  Sample &sample, std::vector<uint8_t> &payload,
                                  CMFormatDescriptionRef *format, bool retain_starting_leading,
                                  bool resume_after_loss) {
  AnnexB access_unit;
  if (const auto status = inspect_annex_b(bytes, hevc_, access_unit); status != KIRINO_OK)
    return status;
  if (!access_unit.picture_type)
    return KIRINO_INVALID_DATA;

  const auto type = *access_unit.picture_type;
  const bool access_point = hevc_ ? hevc_irap(type) : type == 5;
  const bool first = parameter_sets_.empty();
  if ((first || resume_after_loss) && !access_point)
    return KIRINO_OK;
  bool format_changed = first;
  bool suppress_leading = resume_after_loss || (first && !retain_starting_leading);

  if (hevc_ && (type == 8 || type == 9) && no_rasl_irap_pts_ && pts < *no_rasl_irap_pts_)
    return KIRINO_OK;

  AnnexB configuration;
  if (first && !run_config.empty()) {
    if (run_config.size() > max_configuration_bytes)
      return KIRINO_LIMIT;
    if (const auto status = inspect_annex_b(run_config, hevc_, configuration); status != KIRINO_OK)
      return status;
    if (configuration.picture_type)
      return KIRINO_INVALID_DATA;
  }

  if (!hevc_) {
    if (const auto status =
            select_avc_parameters(access_unit, configuration, parameter_sets_, format_changed);
        status != KIRINO_OK)
      return status;
  } else {
    if (first && !run_config.empty()) {
      if (const auto status = read_hevc_parameter_sets(configuration, parameter_sets_);
          status != KIRINO_OK)
        return status;
    }
    const bool sequence_change = std::ranges::any_of(access_unit.units, [&](const auto &nal) {
      return (nal.type == 32 || nal.type == 33) && !has_hevc_parameter_set(parameter_sets_, nal);
    });
    if (parameter_sets_.empty() || sequence_change) {
      if (!access_point)
        return KIRINO_UNSUPPORTED;
      if (const auto status = read_hevc_irap_parameters(bytes, parameter_sets_);
          status != KIRINO_OK)
        return status;
      format_changed = true;
      suppress_leading = suppress_leading || !first;
    } else if (const auto status =
                   update_hevc_parameter_sets(access_unit, parameter_sets_, format_changed);
               status != KIRINO_OK) {
      return status;
    }

    if (resume_after_loss && !has_hevc_irap_pps(access_unit, parameter_sets_))
      return KIRINO_INVALID_DATA;
    if (suppress_leading || (type >= 16 && type <= 18))
      no_rasl_irap_pts_ = pts;
    else if (type < 6 || type > 9)
      no_rasl_irap_pts_.reset();
  }

  if (access_unit.length_prefixed_size > available)
    return KIRINO_LIMIT;
  payload.reserve(access_unit.length_prefixed_size);
  for (const auto &nal : access_unit.units) {
    const auto size = CFSwapInt32HostToBig(static_cast<uint32_t>(nal.bytes.size()));
    const auto *prefix = reinterpret_cast<const uint8_t *>(&size);
    payload.insert(payload.end(), prefix, prefix + sizeof(size));
    payload.insert(payload.end(), nal.bytes.begin(), nal.bytes.end());
  }

  // A CRA with retained RASL pictures still requires pre-CRA references.
  sample.partial_sync = hevc_ && type == 21 && !suppress_leading;
  sample.random_access = access_point && !sample.partial_sync;
  sample.depends_on_others = !access_point;
  sample.is_depended_on_by_others = access_unit.reference;
  if (format_changed) {
    if (hevc_) {
      // H.265 allows the PPS to be supplied out of band. Give identical PPS
      // data the same TemporalId in the format description on every replay.
      for (auto &set : parameter_sets_)
        if (nal_type(true, set.front()) == 34)
          set[1] = (set[1] & 0xf8) | 1;
    }
    const auto status = make_format(hevc_, parameter_sets_, format);
    if (status != noErr)
      return status == kCMFormatDescriptionError_AllocationFailed ? KIRINO_NO_MEMORY
                                                                  : KIRINO_INVALID_DATA;
  }
  return KIRINO_OK;
}
} // namespace kirino::media_reader
