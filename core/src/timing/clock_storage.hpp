// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "analysis/budget.hpp"
#include "mmt/sample.hpp"
#include <type_traits>
#include <variant>

namespace kirino::timing {
using ClockAllocator = std::variant<std::shared_ptr<analysis::Budget>, mmt::Budget>;
using ClockReservation =
    std::variant<std::unique_ptr<analysis::Reservation>, std::shared_ptr<const mmt::Reservation>>;
inline constexpr size_t clock_allocation_overhead = 256;

inline ClockReservation reserve_clock(const ClockAllocator &allocator, analysis::Usage usage) {
  try {
    return std::visit(
        [&](auto owner) -> ClockReservation {
          if constexpr (std::is_same_v<decltype(owner), std::shared_ptr<analysis::Budget>>)
            return std::make_unique<analysis::Reservation>(std::move(owner), usage);
          else
            return owner.reserve(mmt::StorageKind::index, usage.storage);
        },
        allocator);
  } catch (const api::Error &error) {
    if (error.status == KIRINO_LIMIT)
      throw analysis::Limit{};
    throw;
  }
}
} // namespace kirino::timing
