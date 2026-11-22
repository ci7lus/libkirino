// SPDX-License-Identifier: MPL-2.0
#include "budget.hpp"
#include <algorithm>
#include <cassert>

namespace kirino::dvr {
std::shared_ptr<Lease> Budget::reserve(size_t bytes, LeaseKind kind, AllocationDomain domain) {
  auto result = std::shared_ptr<Lease>(new Lease(shared_from_this(), 0, kind, domain));
  std::lock_guard lock(mutex_);
  if (domain == AllocationDomain::history && history_maximum_ < maximum_ &&
      bytes > history_maximum_ - history_used_)
    throw ResourceError(KIRINO_DVR_RESOURCE_HISTORY, KIRINO_DVR_UNIT_BYTES, bytes, history_used_,
                        history_maximum_);
  if (bytes > maximum_ - used_)
    throw ResourceError(resource_, KIRINO_DVR_UNIT_BYTES, bytes, used_, maximum_);
  result->bytes_ = bytes;
  if (domain == AllocationDomain::history)
    history_used_ += bytes;
  used_ += bytes;
  if (kind == LeaseKind::reservation)
    reserved_ += bytes;
  peak_ = std::max(peak_, used_);
  return result;
}

size_t Budget::used() const {
  std::lock_guard lock(mutex_);
  return used_;
}

size_t Budget::peak() const {
  std::lock_guard lock(mutex_);
  return peak_;
}

size_t Budget::storage() const {
  std::lock_guard lock(mutex_);
  return used_ - reserved_;
}

void Lease::commit() {
  std::lock_guard lock(budget_->mutex_);
  if (kind_ == LeaseKind::reservation) {
    budget_->reserved_ -= bytes_;
    kind_ = LeaseKind::storage;
  }
}

void Lease::exchange_domains(Lease &other) {
  assert(budget_ == other.budget_ && bytes_ == other.bytes_);
  std::lock_guard lock(budget_->mutex_);
  std::swap(domain_, other.domain_);
}

Lease::~Lease() {
  std::lock_guard lock(budget_->mutex_);
  budget_->used_ -= bytes_;
  if (domain_ == AllocationDomain::history)
    budget_->history_used_ -= bytes_;
  if (kind_ == LeaseKind::reservation)
    budget_->reserved_ -= bytes_;
}
} // namespace kirino::dvr
