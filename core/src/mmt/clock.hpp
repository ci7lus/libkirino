// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "sample.hpp"

namespace kirino::mmt {
struct SourcePoint {
  uint64_t ntp = 0;
  int64_t ticks = 0;
  uint32_t timescale = 0;
};

std::optional<int> compare(SourcePoint, SourcePoint) noexcept;
std::optional<SourcePoint> native_decode_point(const SourceTiming &) noexcept;
std::optional<SourcePoint> native_presentation_point(const SourceTiming &) noexcept;
// Converts an exact source point onto the shared microsecond origin, rounding
// once to sample ticks (nearest, ties away from zero).
std::optional<int64_t> timeline_ticks(SourcePoint, int64_t origin_us, int32_t timescale) noexcept;

struct HeadCoordinate {
  KirinoTime media{};
  int64_t seconds = 0;
  uint64_t numerator = 0, denominator = 1;
  bool rounded = false;
};

std::optional<HeadCoordinate> declared_head(const Sample::Header &) noexcept;
int compare_heads(const HeadCoordinate &, const HeadCoordinate &) noexcept;

class Clock final {
public:
  class TrackState {
    friend class Clock;
    uint64_t epoch_ = 0;
    int32_t timescale_ = 0;
    std::optional<SourcePoint> decode_;
    bool established_ = false, bridging_ = false;

  public:
    TrackState() = default;
  };

  KirinoStatus observe(TrackState &, const TrackConfiguration::Description &,
                       Sample::Header &) noexcept;
  KirinoStatus retire(const TrackState &) noexcept;
  KirinoStatus reset() noexcept;

  uint64_t epoch() const noexcept { return epoch_; }

  uint64_t breaks() const noexcept { return breaks_; }

private:
  uint64_t epoch_ = 1, breaks_ = 0;
  KirinoServiceID service_{};
  bool received_av_ = false;
  std::optional<uint64_t> initial_av_offset_;
};
} // namespace kirino::mmt
