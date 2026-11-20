// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/information.hpp"

namespace kirino::timing {
struct MMTClockReceipt {
  mmt::UdpFlow flow;
  uint64_t offset = 0, ntp = 0, gap_serial = 0;
  int32_t era = 0;
  uint8_t leap = 0;
  int8_t precision = 0;
  int64_t utc = 0, uncertainty_us = 0;
  bool qualified = false;
};

inline bool same_clock_domain(const MMTClockReceipt &a, const MMTClockReceipt &b) noexcept {
  return a.flow == b.flow && a.era == b.era && a.leap == b.leap;
}
} // namespace kirino::timing
