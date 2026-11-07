// SPDX-License-Identifier: MPL-2.0
#include "dvr_clock.hpp"

namespace kirino::time {
namespace {
constexpr uint64_t mask = (uint64_t(1) << 33) - 1, half = uint64_t(1) << 32;
}

bool valid_dvr_clock(const KirinoDVRClockBinding &c, KirinoSourceID source,
                     uint16_t service) noexcept {
  if (c.transport != KIRINO_DVR_TRANSPORT_TS ||
      (c.coordinate_kind != KIRINO_DVR_NORMALIZED_TS && c.coordinate_kind != KIRINO_DVR_RAW_HTTP) ||
      !c.dvr_id || !source.value || c.source.value != source.value ||
      c.service.source.value != source.value || !c.service.value || !c.timeline_epoch ||
      !c.ts_service_id || (service && c.ts_service_id != service) ||
      c.bootstrap_begin >= c.bootstrap_end || c.pcr_offset < c.bootstrap_begin ||
      c.bootstrap_end - c.bootstrap_begin < 188 || c.pcr_offset > c.bootstrap_end - 188 ||
      c.raw_pcr90k > mask || (uint64_t(c.expanded_pcr90k) & mask) != c.raw_pcr90k)
    return false;
  if (c.coordinate_kind == KIRINO_DVR_NORMALIZED_TS &&
      (c.bootstrap_begin % 188 || c.bootstrap_end % 188 || c.pcr_offset % 188))
    return false;
  auto delta = __int128(c.target_pts90k) - c.expanded_pcr90k;
  if (delta <= -__int128(half) || delta >= half)
    return false;
  TimestampNormalizer t{{{1, 90000}, 33}};
  TimestampOutput out;
  return t.normalize({c.expanded_pcr90k, {}, {}, false}, out) == NormalizeStatus::ok;
}

DVRClock::DVRClock(const KirinoDVRClockBinding &c) noexcept : reference_(c.expanded_pcr90k) {
  TimestampOutput out;
  (void)time_.normalize({reference_, {}, {}, false}, out);
}

NormalizeStatus DVRClock::normalize(TimestampInput input, TimestampOutput &out) noexcept {
  auto ambiguous = [&](std::optional<int64_t> value, int64_t reference) {
    return value && ((uint64_t(*value) - uint64_t(reference)) & mask) == half;
  };
  if (input.discontinuity || ambiguous(input.dts_ticks, reference_) ||
      ambiguous(input.pts_ticks, input.dts_ticks.value_or(reference_)))
    return NormalizeStatus::invalid_argument;
  if (input.pts_ticks)
    input.pts_ticks = int64_t(uint64_t(*input.pts_ticks) & mask);
  if (input.dts_ticks)
    input.dts_ticks = int64_t(uint64_t(*input.dts_ticks) & mask);
  auto status = time_.normalize(input, out);
  if (status == NormalizeStatus::ok)
    reference_ = out.dts_ticks.value_or(out.pts_ticks.value_or(reference_));
  return status;
}
} // namespace kirino::time
