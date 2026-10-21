// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstdint>
#include <limits>

namespace kirino::api {
inline bool allocate_monotonic(std::atomic<uint64_t> &next, uint64_t &value) noexcept {
  auto current = next.load();
  while (current != std::numeric_limits<uint64_t>::max()) {
    if (next.compare_exchange_weak(current, current + 1)) {
      value = current;
      return true;
    }
  }
  return false;
}
} // namespace kirino::api
