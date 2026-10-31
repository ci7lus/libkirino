// SPDX-License-Identifier: MPL-2.0
#include "duration.hpp"
#include "clock.hpp"
#include <limits>

namespace kirino::mmt {
namespace {
using Wide = __int128;

bool multiply(Wide a, Wide b, Wide &out) { return !__builtin_mul_overflow(a, b, &out); }

bool add(Wide a, Wide b, Wide &out) { return !__builtin_add_overflow(a, b, &out); }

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
  Wide scales, anchor, left, right, offset, numerator, denominator;
  if (!a.timescale || !b.timescale || !multiply(a.timescale, b.timescale, scales) ||
      !multiply(Wide(b.ntp) - a.ntp, scales, anchor) || !multiply(b.ticks, a.timescale, left) ||
      !multiply(a.ticks, b.timescale, right) || !add(left, -right, offset) ||
      !multiply(offset, Wide(1) << 32, offset) || !add(anchor, offset, numerator) ||
      !multiply(scales, Wide(1) << 32, denominator))
    return {};
  return rational(numerator, denominator, epoch);
}

KirinoTime sum(KirinoTime a, KirinoTime b) {
  Wide numerator, left, right, denominator;
  if (!a.valid || !b.valid || !multiply(a.value, b.timescale, left) ||
      !multiply(b.value, a.timescale, right) || !add(left, right, numerator) ||
      !multiply(a.timescale, b.timescale, denominator))
    return {};
  return rational(numerator, denominator, a.epoch);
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
