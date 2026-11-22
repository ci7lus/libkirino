// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "failure.hpp"
#include <algorithm>
#include <memory>
#include <mutex>

namespace kirino::dvr {
enum class LeaseKind { storage, reservation };
enum class AllocationDomain { general, history };
class Budget;

class Lease {
  friend class Budget;
  std::shared_ptr<Budget> budget_;
  size_t bytes_;
  LeaseKind kind_;
  AllocationDomain domain_;

  Lease(std::shared_ptr<Budget> budget, size_t bytes, LeaseKind kind, AllocationDomain domain)
      : budget_(std::move(budget)), bytes_(bytes), kind_(kind), domain_(domain) {}

public:
  ~Lease();
  void commit();
  void exchange_domains(Lease &);
  Lease(const Lease &) = delete;
  Lease &operator=(const Lease &) = delete;
};

class Budget : public std::enable_shared_from_this<Budget> {
  friend class Lease;
  const size_t maximum_, history_maximum_;
  const KirinoDVRResourceKind resource_;
  mutable std::mutex mutex_;
  size_t used_ = 0, reserved_ = 0, peak_ = 0, history_used_ = 0;

public:
  explicit Budget(size_t maximum, KirinoDVRResourceKind resource = KIRINO_DVR_RESOURCE_TOTAL,
                  size_t history_maximum = SIZE_MAX)
      : maximum_(maximum), history_maximum_(std::min(maximum, history_maximum)),
        resource_(resource) {}

  std::shared_ptr<Lease> reserve(size_t, LeaseKind = LeaseKind::storage,
                                 AllocationDomain = AllocationDomain::general);
  size_t used() const;
  size_t peak() const;
  size_t storage() const;
};
} // namespace kirino::dvr
