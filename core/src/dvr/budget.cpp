// SPDX-License-Identifier: MPL-2.0
#include "budget.hpp"
#include <algorithm>

namespace kirino::dvr {
std::shared_ptr<Lease> Budget::reserve(size_t bytes) {
  auto result = std::shared_ptr<Lease>(new Lease(shared_from_this(), 0));
  std::lock_guard lock(mutex_);
  if (bytes > maximum_ - used_)
    throw api::Error{KIRINO_LIMIT};
  result->bytes_ = bytes;
  used_ += bytes;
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

Lease::~Lease() {
  std::lock_guard lock(budget_->mutex_);
  budget_->used_ -= bytes_;
}
} // namespace kirino::dvr
