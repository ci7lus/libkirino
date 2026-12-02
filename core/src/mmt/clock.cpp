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

// A loss that resumes within this much source time of the last qualified
// decode point continues the timeline: an MPU (one GOP) is well under it.
constexpr uint64_t max_bridged_loss_seconds = 2;

bool resumes(SourcePoint point, SourcePoint last) noexcept {
  const auto order = compare(point, last);
  if (!order || *order < 0 || last.ntp > UINT64_MAX - (max_bridged_loss_seconds << 32))
    return false;
  last.ntp += max_bridged_loss_seconds << 32;
  const auto bound = compare(point, last);
  return bound && *bound <= 0;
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

namespace {
std::optional<SourcePoint> native_point(const SourceTiming &timing, int64_t offset) noexcept {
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
  return SourcePoint{anchor, offset, timing.timescale};
}
} // namespace

std::optional<SourcePoint> native_decode_point(const SourceTiming &timing) noexcept {
  return native_point(timing, timing.dts_offset);
}

std::optional<SourcePoint> native_presentation_point(const SourceTiming &timing) noexcept {
  return native_point(timing, timing.pts_offset);
}

std::optional<int64_t> timeline_ticks(SourcePoint point, int64_t origin_us,
                                      int32_t timescale) noexcept {
  if (timescale <= 0)
    return {};
  const auto source = coordinate(point);
  if (!source)
    return {};
  auto seconds = origin_us / 1000000, micros = origin_us % 1000000;
  if (micros < 0) {
    --seconds;
    micros += 1000000;
  }
  // Separate seconds before multiplying: even a full int64 offset and uint32
  // source scale leave the fractional numerator below 2^116 after rescaling.
  const auto denominator = __int128(source->denominator) * 1000000;
  const auto fraction =
      (__int128(source->numerator) * 1000000 - __int128(micros) * source->denominator) * timescale;
  auto ticks = (__int128(source->seconds) - seconds) * timescale + fraction / denominator;
  auto remainder = fraction % denominator;
  if (remainder < 0) {
    --ticks;
    remainder += denominator;
  }
  if (remainder * 2 > denominator || (remainder * 2 == denominator && ticks >= 0))
    ++ticks;
  if (ticks < INT64_MIN || ticks > INT64_MAX)
    return {};
  return int64_t(ticks);
}

std::optional<HeadCoordinate> declared_head(const Sample::Header &h) noexcept {
  if (!h.source_timing || !h.source_timing->declaration || !h.pts.valid || h.pts.timescale <= 0)
    return {};
  const auto &t = *h.source_timing;
  const auto &d = t.declaration->value;
  const auto &e = d.extended;
  if (!d.timescale || !e.uniform_pts_offsets || e.dts_pts_offsets.empty() ||
      e.dts_pts_offsets.size() != e.pts_offsets.size())
    return {};
  int64_t minimum = INT64_MAX;
  for (size_t i = 0; i < e.dts_pts_offsets.size(); ++i)
    minimum = std::min(minimum, -int64_t(e.decoding_time_offset) + int64_t(i) * e.pts_offsets[0] +
                                    e.dts_pts_offsets[i]);
  const auto numerator =
      __int128(h.pts.value) * d.timescale + (__int128(minimum) - t.pts_offset) * h.pts.timescale;
  const auto denominator = uint64_t(h.pts.timescale) * d.timescale;
  auto seconds = numerator / denominator, fraction = numerator % denominator;
  if (fraction < 0) {
    --seconds;
    fraction += denominator;
  }
  const auto value = seconds * 1000000 + fraction * 1000000 / denominator;
  if (value < INT64_MIN || value > INT64_MAX || seconds < INT64_MIN || seconds > INT64_MAX)
    return {};
  HeadCoordinate out;
  out.media = {int64_t(value), 1000000, 0, true};
  out.seconds = int64_t(seconds);
  out.numerator = uint64_t(fraction);
  out.denominator = denominator;
  out.rounded =
      fraction * 1000000 % denominator || __int128(h.pts.value) * 1000000 % h.pts.timescale;
  return out;
}

int compare_heads(const HeadCoordinate &a, const HeadCoordinate &b) noexcept {
  if (a.seconds != b.seconds)
    return a.seconds < b.seconds ? -1 : 1;
  int order = 0;
  (void)time::compare_fractions(a.numerator, a.denominator, b.numerator, b.denominator, order);
  return order;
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
  const bool initial =
      !state.epoch_ &&
      (header.discontinuity_reason == DiscontinuityReason::initial_track ||
       (header.discontinuity_reason == DiscontinuityReason::continuity_loss &&
        header.continuity_loss_offset && initial_av_offset_ &&
        *header.continuity_loss_offset < *initial_av_offset_ && header.source_timing &&
        header.source_timing->ordinal_qualified && header.source_timing->mpu_head &&
        *header.continuity_loss_offset < header.source_timing->mpu_head->begin));
  // A configuration change that the provider carried across with the MPU
  // ordinal and timing intact continues the timeline. The configuration
  // revision alone does not start a new epoch; decode order still does.
  const bool reconfigured =
      header.discontinuity_reason == DiscontinuityReason::configuration_change;
  // A continuity loss keeps the epoch, so media read before it still plays.
  // A track first seen after a loss has no earlier time to contradict. A timed
  // track's untimed units are dropped downstream, and the epoch holds if it
  // resumes shortly after its last decode point.
  const bool lost = header.discontinuity_reason == DiscontinuityReason::continuity_loss;
  const bool bridging = same_generation && state.decode_ && (state.bridging_ || lost);
  const bool bridged =
      (!state.epoch_ && lost) || (bridging && (!point || resumes(*point, *state.decode_)));
  bool changed = received_av_ && ((header.discontinuity && !initial && !reconfigured && !bridged) ||
                                  service_.source.value != configuration.service.source.value ||
                                  service_.value != configuration.service.value);
  if (same_generation) {
    changed |= state.timescale_ != header.dts.timescale;
    changed |= bridging ? !bridged : state.established_ && bool(point) != bool(state.decode_);
    if (point && state.decode_) {
      const auto order = compare(*point, *state.decode_);
      changed |= !order || *order < 0;
    }
  }
  if (received_av_ && header.discontinuity && !initial && lost) {
    if (breaks_ == UINT64_MAX)
      return KIRINO_LIMIT;
    ++breaks_;
  }
  header.timeline_breaks = breaks_;
  if (changed) {
    if (epoch_ == UINT64_MAX)
      return KIRINO_LIMIT;
    ++epoch_;
    header.discontinuity = true;
  } else if (reconfigured) {
    header.discontinuity = false;
  }
  if (same_generation && !state.established_ && point && !state.decode_)
    header.discontinuity = true;
  if (!point) {
    header.pts.valid = false;
    header.dts.valid = false;
  }
  stamp(header, epoch_);
  state.epoch_ = epoch_;
  state.timescale_ = header.dts.timescale;
  state.bridging_ = !changed && bridging && !point;
  if (!state.bridging_)
    state.decode_ = point;
  state.established_ |= bool(point);
  service_ = configuration.service;
  if (!received_av_ && header.input_range)
    initial_av_offset_ = header.input_range->begin;
  received_av_ = true;
  return KIRINO_OK;
}

KirinoStatus Clock::reset() noexcept {
  if (epoch_ == UINT64_MAX)
    return KIRINO_LIMIT;
  ++epoch_;
  received_av_ = false;
  initial_av_offset_.reset();
  return KIRINO_OK;
}

KirinoStatus Clock::retire(const TrackState &state) noexcept {
  return received_av_ && state.epoch_ == epoch_ ? reset() : KIRINO_OK;
}
} // namespace kirino::mmt
