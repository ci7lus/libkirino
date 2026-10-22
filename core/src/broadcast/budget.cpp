// SPDX-License-Identifier: MPL-2.0
#include "budget.hpp"

namespace kirino::broadcast {
std::unique_ptr<BroadcastLease> BroadcastBudget::reserve(size_t bytes, const void *owner,
                                                         bool public_handle, LeaseKind kind,
                                                         LeaseCategory category) {
  auto lease = std::make_unique<BroadcastLease>();
  if (!owner)
    owner = lease.get();
  auto self = shared_from_this();
  std::lock_guard lock(mutex_);
  if (public_handle && handles_ >= max_handles_)
    throw api::Error{KIRINO_LIMIT};
  if ((kind == LeaseKind::reservation && reservations_ >= max_reservations_) ||
      (kind == LeaseKind::waiter && waiters_ >= max_waiters_) ||
      (kind == LeaseKind::copied_bytes && bytes > max_copied_ - copied_))
    throw api::Error{KIRINO_LIMIT};
  auto found = retained_.find(owner);
  if (found != retained_.end()) {
    if (found->second.bytes != bytes)
      throw api::Error{KIRINO_INVALID_DATA};
    ++found->second.handles;
  } else {
    if (bytes > max_bytes_ - bytes_)
      throw api::Error{KIRINO_LIMIT};
    if (kind == LeaseKind::copied_bytes)
      category = LeaseCategory::copied;
    retained_.emplace(owner, Entry{bytes, 1, false, category});
    categories_[size_t(category)] += bytes;
    bytes_ += bytes;
  }
  if (public_handle)
    ++handles_;
  if (kind == LeaseKind::reservation)
    ++reservations_;
  if (kind == LeaseKind::waiter)
    ++waiters_;
  if (kind == LeaseKind::copied_bytes)
    copied_ += bytes;
  lease->kind_ = kind;
  lease->public_handle_ = public_handle;
  lease->budget_ = std::move(self);
  lease->owner_ = owner;
  return lease;
}

void BroadcastBudget::release(const void *owner, bool public_handle, LeaseKind kind) noexcept {
  std::lock_guard lock(mutex_);
  auto found = retained_.find(owner);
  if (public_handle)
    --handles_;
  if (kind == LeaseKind::reservation)
    --reservations_;
  if (kind == LeaseKind::waiter)
    --waiters_;
  if (kind == LeaseKind::copied_bytes)
    copied_ -= found->second.bytes;
  if (--found->second.handles == 0) {
    bytes_ -= found->second.bytes;
    categories_[size_t(found->second.category)] -= found->second.bytes;
    if (found->second.metadata)
      metadata_ -= found->second.bytes;
    retained_.erase(found);
  }
}

size_t BroadcastBudget::metadata_bytes() const {
  std::lock_guard lock(mutex_);
  return metadata_;
}

size_t BroadcastBudget::retained_bytes() const {
  std::lock_guard lock(mutex_);
  return bytes_;
}

size_t BroadcastBudget::handle_count() const {
  std::lock_guard lock(mutex_);
  return handles_;
}

BroadcastLease::~BroadcastLease() {
  if (budget_)
    budget_->release(owner_, public_handle_, kind_);
}

void BroadcastLease::resize(size_t bytes) { budget_->resize(owner_, bytes); }

void BroadcastLease::commit_metadata(size_t bytes) { budget_->resize(owner_, bytes, true); }

void BroadcastBudget::resize(const void *owner, size_t bytes, std::optional<bool> category) {
  std::lock_guard lock(mutex_);
  auto &entry = retained_.at(owner);
  if (entry.handles != 1)
    throw api::Error{KIRINO_INVALID_DATA};
  if (bytes > max_bytes_ - (bytes_ - entry.bytes))
    throw api::Error{KIRINO_LIMIT};
  bool metadata = category.value_or(entry.metadata);
  auto old_metadata = entry.metadata ? entry.bytes : 0;
  if (metadata && bytes > max_metadata_ - (metadata_ - old_metadata))
    throw api::Error{KIRINO_LIMIT};
  categories_[size_t(entry.category)] -= entry.bytes;
  if (metadata && entry.category == LeaseCategory::control)
    entry.category = LeaseCategory::metadata;
  categories_[size_t(entry.category)] += bytes;
  metadata_ = metadata_ - old_metadata + (metadata ? bytes : 0);
  bytes_ = bytes_ - entry.bytes + bytes;
  entry.bytes = bytes;
  entry.metadata = metadata;
}
} // namespace kirino::broadcast

KirinoBroadcastRetention kirino::broadcast::BroadcastBudget::usage() const {
  std::lock_guard lock(mutex_);
  return {bytes_,         metadata_,      copied_,        bytes_ - copied_, handles_,
          reservations_,  waiters_,       categories_[0], categories_[1],   categories_[2],
          categories_[3], categories_[4], categories_[5], categories_[6]};
}
