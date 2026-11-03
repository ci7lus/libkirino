// SPDX-License-Identifier: MPL-2.0
#include "clock.hpp"
#include "timing/timestamp_domain.hpp"

namespace kirino::mmt {
namespace {
struct Coordinate {
  int64_t seconds;
  uint64_t numerator, denominator;
};

std::optional<Coordinate> coordinate(SourcePoint point) noexcept {
  if (!point.timescale)
    return {};
  const auto scale = static_cast<int64_t>(point.timescale);
  auto seconds = point.ticks / scale;
  auto remainder = point.ticks % scale;
  if (remainder < 0) {
    --seconds;
    remainder += scale;
  }
  const auto anchor_seconds = static_cast<int64_t>(point.ntp >> 32);
  if (seconds > INT64_MAX - anchor_seconds)
    return {};
  seconds += anchor_seconds;
  const auto denominator = uint64_t(point.timescale) << 32;
  const auto left = uint64_t(uint32_t(point.ntp)) * point.timescale;
  const auto right = uint64_t(remainder) << 32;
  uint64_t numerator;
  if (left >= denominator - right) {
    if (seconds == INT64_MAX)
      return {};
    ++seconds;
    numerator = left - (denominator - right);
  } else
    numerator = left + right;
  return Coordinate{seconds, numerator, denominator};
}

void stamp(Sample::Header &header, uint64_t epoch) noexcept {
  header.epoch = epoch;
  for (auto *value : {&header.pts, &header.dts, &header.duration})
    value->epoch = epoch;
  for (auto *value : {&header.source_ntp, &header.subtitle_reference_start_pts})
    if (*value)
      (*value)->epoch = epoch;
}
} // namespace

std::optional<int> compare(SourcePoint left, SourcePoint right) noexcept {
  const auto distance = left.ntp >= right.ntp ? left.ntp - right.ntp : right.ntp - left.ntp;
  if (distance > INT64_MAX)
    return {};
  const auto a = coordinate(left), b = coordinate(right);
  if (!a || !b)
    return {};
  if (a->seconds != b->seconds)
    return a->seconds < b->seconds ? -1 : 1;
  int order;
  if (!time::compare_fractions(a->numerator, a->denominator, b->numerator, b->denominator, order))
    return {};
  return order;
}

std::optional<SourcePoint> native_decode_point(const SourceTiming &timing) noexcept {
  if (!timing.timescale)
    return {};
  auto anchor = timing.ntp;
  if (timing.applied_leap_correction >= 0) {
    const auto correction = uint64_t(timing.applied_leap_correction);
    if (correction > UINT64_MAX - anchor)
      return {};
    anchor += correction;
  } else {
    const auto correction = uint64_t(-(timing.applied_leap_correction + 1)) + 1;
    if (anchor < correction)
      return {};
    anchor -= correction;
  }
  return SourcePoint{anchor, timing.dts_offset, timing.timescale};
}

KirinoStatus Clock::observe(TrackState &state, const TrackConfiguration::Description &configuration,
                            Sample::Header &header) noexcept {
  if (configuration.kind != KIRINO_MEDIA_VIDEO && configuration.kind != KIRINO_MEDIA_AUDIO) {
    stamp(header, epoch_);
    return KIRINO_OK;
  }
  // An access unit whose ordinal within its MPU is no longer proven (a lost
  // packet or unit since the MPU head) cannot take a descriptor offset: until
  // the next head re-qualifies the track it is treated as having no source time.
  const auto point = header.source_timing && header.source_timing->ordinal_qualified
                         ? native_decode_point(*header.source_timing)
                         : std::nullopt;
  const bool same_generation = state.epoch_ == epoch_;
  bool changed = received_av_ && (header.discontinuity ||
                                  service_.source.value != configuration.service.source.value ||
                                  service_.value != configuration.service.value);
  if (same_generation) {
    changed |=
        state.revision_ != configuration.revision || state.timescale_ != header.dts.timescale;
    changed |= bool(point) != bool(state.decode_);
    if (point && state.decode_) {
      const auto order = compare(*point, *state.decode_);
      changed |= !order || *order < 0;
    }
  }
  if (changed) {
    if (epoch_ == UINT64_MAX)
      return KIRINO_LIMIT;
    ++epoch_;
    header.discontinuity = true;
  }
  if (!point) {
    header.pts.valid = false;
    header.dts.valid = false;
  }
  stamp(header, epoch_);
  state.epoch_ = epoch_;
  state.revision_ = configuration.revision;
  state.timescale_ = header.dts.timescale;
  state.decode_ = point;
  service_ = configuration.service;
  received_av_ = true;
  return KIRINO_OK;
}

KirinoStatus Clock::reset() noexcept {
  if (epoch_ == UINT64_MAX)
    return KIRINO_LIMIT;
  ++epoch_;
  received_av_ = false;
  return KIRINO_OK;
}

KirinoStatus Clock::retire(const TrackState &state) noexcept {
  return received_av_ && state.epoch_ == epoch_ ? reset() : KIRINO_OK;
}
} // namespace kirino::mmt
