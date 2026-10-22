// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include "timestamp_domain.hpp"

namespace kirino::time {
bool valid_dvr_clock(const KirinoDVRClockBinding &, KirinoSourceID, uint16_t service) noexcept;

class DVRClock {
  TimestampNormalizer time_{{{1, 90000}, 33}};
  int64_t reference_;

public:
  explicit DVRClock(const KirinoDVRClockBinding &) noexcept;
  NormalizeStatus normalize(TimestampInput, TimestampOutput &) noexcept;
};
} // namespace kirino::time
