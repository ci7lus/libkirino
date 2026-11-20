// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "storage/retained_budget.hpp"
#include "timing/mmt_clock_receipt.hpp"

namespace kirino::mmt {
struct ApplicationClockReceipt {
  storage::RetainedLease lease;
  timing::MMTClockReceipt value;

  ApplicationClockReceipt(std::shared_ptr<storage::RetainedBudget> budget,
                          timing::MMTClockReceipt receipt)
      : lease(std::move(budget), sizeof(ApplicationClockReceipt) + 64), value(std::move(receipt)) {}
};

using ApplicationClock = std::shared_ptr<const ApplicationClockReceipt>;

struct ApplicationActivation {
  struct Window {
    uint64_t offset = 0;
    ApplicationClock before, after;
    bool interrupted = false;
    void observe(const ApplicationClock &) noexcept;
  };

  Window original, recovery;
  ApplicationActivation() = default;
  ApplicationActivation(uint64_t offset, const ApplicationClock &latest);

  void observe(const ApplicationClock &clock) noexcept {
    original.observe(clock);
    recovery.observe(clock);
  }

  void reconfirm(uint64_t offset, const ApplicationClock &latest) noexcept;
};

struct ApplicationStateTiming {
  ApplicationActivation route, ait, layout, directory;

  void observe(const ApplicationClock &clock) noexcept {
    route.observe(clock);
    ait.observe(clock);
    layout.observe(clock);
    directory.observe(clock);
  }
};
} // namespace kirino::mmt
