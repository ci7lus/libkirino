// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/types.h"
#include <array>
#include <optional>

namespace kirino::timing {
struct SeekRateScope {
  KirinoObservationID observation{};
  uint64_t native_epoch = 0;
  uint16_t service_id = 0;
  KirinoTrackID track{};
  uint64_t media_revision = 0;
};

struct SeekRateObservation {
  SeekRateScope scope;
  KirinoTime dts{}, pts{};
  int64_t physical_offset = -1;
};

struct SeekRateAnchor {
  KirinoTime pts;
  int64_t physical_offset;
};

struct SeekRateValue {
  uint64_t byte_delta, interval_us;
  std::optional<SeekRateAnchor> anchor;
};

struct SeekRateSnapshot {
  SeekRateScope scope;
  uint64_t revision;
  std::optional<SeekRateValue> value;
};

class SeekRateObserver {
public:
  void observe(const SeekRateObservation &) noexcept;
  void reset(const SeekRateScope &) noexcept;
  SeekRateSnapshot snapshot() const noexcept;

private:
  enum class Basis { dts, pts };

  struct Point {
    int64_t time, offset;
    KirinoTime pts;
  };

  SeekRateScope scope_{};
  uint64_t revision_ = 0;
  std::array<Point, 128> points_{};
  size_t begin_ = 0, count_ = 0;
  std::optional<Basis> basis_;
  std::optional<Point> previous_;

  const Point &at(size_t n) const noexcept { return points_[(begin_ + n) % points_.size()]; }
};
} // namespace kirino::timing
