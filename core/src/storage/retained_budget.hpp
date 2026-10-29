// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <algorithm>
#include <cassert>
#include <memory>
#include <mutex>
#include <utility>

namespace kirino::storage {
class RetainedBudget {
public:
  struct Usage {
    size_t bytes = 0, peak_bytes = 0;
  };

  explicit RetainedBudget(size_t limit) : limit_(limit) {}

  bool try_acquire(size_t bytes) {
    std::lock_guard lock(mutex_);
    if (bytes > limit_ - used_.bytes)
      return false;
    used_.bytes += bytes;
    used_.peak_bytes = std::max(used_.peak_bytes, used_.bytes);
    return true;
  }

  void release(size_t bytes) noexcept {
    std::lock_guard lock(mutex_);
    assert(bytes <= used_.bytes);
    used_.bytes -= bytes;
  }

  size_t available() const {
    std::lock_guard lock(mutex_);
    return limit_ - used_.bytes;
  }

  Usage usage() const {
    std::lock_guard lock(mutex_);
    return used_;
  }

private:
  mutable std::mutex mutex_;
  const size_t limit_;
  Usage used_;
};

class RetainedLease {
  std::shared_ptr<RetainedBudget> budget_;
  size_t bytes_ = 0;

public:
  RetainedLease() = default;

  RetainedLease(std::shared_ptr<RetainedBudget> budget, size_t bytes) : budget_(std::move(budget)) {
    resize(bytes);
  }

  RetainedLease(RetainedLease &&other) noexcept
      : budget_(std::move(other.budget_)), bytes_(std::exchange(other.bytes_, 0)) {}

  RetainedLease &operator=(RetainedLease &&other) noexcept {
    if (this == &other)
      return *this;
    reset();
    budget_ = std::move(other.budget_);
    bytes_ = std::exchange(other.bytes_, 0);
    return *this;
  }

  RetainedLease(const RetainedLease &) = delete;
  RetainedLease &operator=(const RetainedLease &) = delete;

  ~RetainedLease() { reset(); }

  void reset() noexcept {
    if (budget_)
      budget_->release(std::exchange(bytes_, 0));
    budget_.reset();
  }

  void resize(size_t bytes) {
    assert(budget_ || bytes == 0);
    if (bytes > bytes_ && !budget_->try_acquire(bytes - bytes_))
      throw api::Error{KIRINO_LIMIT};
    if (bytes < bytes_)
      budget_->release(bytes_ - bytes);
    bytes_ = bytes;
  }

  RetainedLease split(size_t bytes) noexcept {
    assert(bytes <= bytes_);
    RetainedLease result;
    result.budget_ = budget_;
    result.bytes_ = bytes;
    bytes_ -= bytes;
    return result;
  }

  size_t bytes() const { return bytes_; }
};
} // namespace kirino::storage
