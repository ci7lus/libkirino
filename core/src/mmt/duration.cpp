// SPDX-License-Identifier: MPL-2.0
#include "duration.hpp"
#include "clock.hpp"
#include <limits>

namespace kirino::mmt {
namespace {
using Wide = __int128;

// The NTP and tick terms can each exceed the signed 128-bit range before reduction.
bool scale(Wide value, uint64_t factor, Wide &out) {
  if (factor && (value > std::numeric_limits<Wide>::max() / factor ||
                 value < std::numeric_limits<Wide>::min() / factor))
    return false;
  out = value * factor;
  return true;
}

bool add(Wide a, Wide b, Wide &out) {
  if ((b > 0 && a > std::numeric_limits<Wide>::max() - b) ||
      (b < 0 && a < std::numeric_limits<Wide>::min() - b))
    return false;
  out = a + b;
  return true;
}

KirinoTime rational(Wide numerator, Wide denominator, uint64_t epoch) {
  if (numerator < 0 || denominator <= 0)
    return {};
  auto a = numerator, b = denominator;
  while (b) {
    const auto remainder = a % b;
    a = b;
    b = remainder;
  }
  numerator /= a;
  denominator /= a;
  if (numerator > INT64_MAX || denominator > INT32_MAX)
    return {};
  return {int64_t(numerator), int32_t(denominator), epoch, true};
}

KirinoTime distance(SourcePoint a, SourcePoint b, uint64_t epoch) {
  if (!a.timescale || !b.timescale)
    return {};
  constexpr uint64_t ntp_scale = uint64_t{1} << 32;
  const auto scales = uint64_t{a.timescale} * b.timescale;
  const auto ticks = Wide(b.ticks) * a.timescale - Wide(a.ticks) * b.timescale;
  Wide anchor, offset, numerator;
  if (!scale(Wide(b.ntp) - a.ntp, scales, anchor) || !scale(ticks, ntp_scale, offset) ||
      !add(anchor, offset, numerator))
    return {};
  return rational(numerator, Wide(scales) * ntp_scale, epoch);
}

KirinoTime sum(KirinoTime a, KirinoTime b) {
  if (!a.valid || !b.valid)
    return {};
  return rational(Wide(a.value) * b.timescale + Wide(b.value) * a.timescale,
                  Wide(a.timescale) * b.timescale, a.epoch);
}
} // namespace

DurationEvidence observed_duration(std::span<const Witness> witnesses,
                                   std::span<const KirinoTime> terminal) noexcept {
  if (witnesses.empty() || witnesses.size() != terminal.size())
    return {};
  std::optional<SourcePoint> first, last;
  size_t last_index = 0;
  const auto epoch = witnesses.front().header.epoch;
  const auto acquisition = witnesses.front().header.observation.acquisition_epoch;
  const auto correction = witnesses.front().header.source_timing
                              ? witnesses.front().header.source_timing->applied_leap_correction
                              : 0;
  for (size_t i = 0; i < witnesses.size(); ++i) {
    const auto &h = witnesses[i].header;
    if (!h.source_timing || !h.source_timing->timescale || h.corrupt || h.discontinuity ||
        h.epoch != epoch || h.observation.acquisition_epoch != acquisition ||
        h.source_timing->applied_leap_correction != correction)
      return {};
    const SourcePoint point{h.source_timing->ntp, h.source_timing->pts_offset,
                            h.source_timing->timescale};
    if (!first) {
      first = last = point;
      last_index = i;
      continue;
    }
    const auto low = compare(point, *first), high = compare(point, *last);
    if (!low || !high)
      return {};
    if (*low < 0)
      first = point;
    if (*high > 0) {
      last = point;
      last_index = i;
    }
  }
  auto hull = distance(*first, *last, epoch);
  if (terminal[last_index].valid)
    hull = sum(hull, terminal[last_index]);
  if (!hull.valid || hull.value == 0)
    return {};
  return {KIRINO_RESUME_DURATION_PROVISIONAL, hull};
}
} // namespace kirino::mmt
