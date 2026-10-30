// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include "kirino/analysis.h"
#include "storage/retained_budget.hpp"
#include <memory>
#include <mutex>

namespace kirino::analysis {
struct Limit : kirino::api::Error {
  Limit() : Error{KIRINO_LIMIT} {}
};

struct Usage {
  size_t wire = 0, parsed = 0, storage = 0, handles = 0;
};

struct Budget {
  const std::shared_ptr<storage::RetainedBudget> retained;
  mutable std::mutex mutex;
  Usage used;
  size_t max_wire, max_parsed, max_storage, max_handles;
  explicit Budget(const KirinoAnalysisConfig &, std::shared_ptr<storage::RetainedBudget> = {});
  void add(Usage);
  void remove(Usage) noexcept;
  Usage usage() const;
};

struct Reservation {
  std::shared_ptr<Budget> budget;
  Usage charge;
  Reservation(std::shared_ptr<Budget>, Usage);
  ~Reservation();
  Reservation(const Reservation &) = delete;
  Reservation &operator=(const Reservation &) = delete;
};
} // namespace kirino::analysis
