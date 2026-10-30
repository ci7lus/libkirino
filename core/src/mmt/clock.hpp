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

class Clock final {
public:
  class TrackState {
    friend class Clock;
    uint64_t epoch_ = 0, revision_ = 0;
    int32_t timescale_ = 0;
    std::optional<SourcePoint> decode_;

  public:
    TrackState() = default;
  };

  KirinoStatus observe(TrackState &, const TrackConfiguration::Description &,
                       Sample::Header &) noexcept;
  KirinoStatus retire(const TrackState &) noexcept;
  KirinoStatus reset() noexcept;

  uint64_t epoch() const noexcept { return epoch_; }

private:
  uint64_t epoch_ = 1;
  KirinoServiceID service_{};
  bool received_av_ = false;
};
} // namespace kirino::mmt
