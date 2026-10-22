// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <memory>
#include <mutex>

namespace kirino::dvr {
class Budget;

class Lease {
  friend class Budget;
  std::shared_ptr<Budget> budget_;
  size_t bytes_;

  Lease(std::shared_ptr<Budget> budget, size_t bytes) : budget_(std::move(budget)), bytes_(bytes) {}

public:
  ~Lease();
  Lease(const Lease &) = delete;
  Lease &operator=(const Lease &) = delete;
};

class Budget : public std::enable_shared_from_this<Budget> {
  friend class Lease;
  const size_t maximum_;
  mutable std::mutex mutex_;
  size_t used_ = 0, peak_ = 0;

public:
  explicit Budget(size_t maximum) : maximum_(maximum) {}

  std::shared_ptr<Lease> reserve(size_t);
  size_t used() const;
  size_t peak() const;
};
} // namespace kirino::dvr
