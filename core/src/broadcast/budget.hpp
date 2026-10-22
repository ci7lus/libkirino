// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/status_boundary.hpp"
#include <array>
#include <kirino/broadcast.h>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace kirino::broadcast {
enum class LeaseKind { storage, reservation, waiter, copied_bytes };
enum class LeaseCategory { control, metadata, wire, expanded, ingress, raw, event, copied };
class BroadcastBudget;

class BroadcastLease {
  friend class BroadcastBudget;
  std::shared_ptr<BroadcastBudget> budget_;
  const void *owner_ = nullptr;
  bool public_handle_ = false;
  LeaseKind kind_ = LeaseKind::storage;

public:
  ~BroadcastLease();
  void resize(size_t);
  void commit_metadata(size_t);
  BroadcastLease() = default;
  BroadcastLease(const BroadcastLease &) = delete;
  BroadcastLease &operator=(const BroadcastLease &) = delete;
};

class BroadcastBudget : public std::enable_shared_from_this<BroadcastBudget> {
  friend class BroadcastLease;
  const size_t max_bytes_, max_handles_, max_metadata_;
  const size_t max_reservations_, max_waiters_, max_copied_;
  size_t reservations_ = 0, waiters_ = 0, copied_ = 0;
  mutable std::mutex mutex_;

  struct Entry {
    size_t bytes, handles;
    bool metadata = false;
    LeaseCategory category = LeaseCategory::control;
  };

  std::unordered_map<const void *, Entry> retained_;
  std::array<size_t, 8> categories_{};
  size_t bytes_ = 0, handles_ = 0, metadata_ = 0;
  void release(const void *, bool public_handle, LeaseKind) noexcept;
  void resize(const void *, size_t, std::optional<bool> metadata = std::nullopt);

public:
  BroadcastBudget(size_t max_bytes, size_t max_handles, size_t max_metadata = SIZE_MAX,
                  size_t max_reservations = SIZE_MAX, size_t max_waiters = SIZE_MAX,
                  size_t max_copied = SIZE_MAX)
      : max_bytes_(max_bytes), max_handles_(max_handles), max_metadata_(max_metadata),
        max_reservations_(max_reservations), max_waiters_(max_waiters), max_copied_(max_copied) {}

  std::unique_ptr<BroadcastLease> reserve(size_t bytes, const void *owner = nullptr,
                                          bool public_handle = false,
                                          LeaseKind kind = LeaseKind::storage,
                                          LeaseCategory category = LeaseCategory::control);
  KirinoBroadcastRetention usage() const;
  size_t metadata_bytes() const;
  size_t retained_bytes() const;

  size_t max_bytes() const { return max_bytes_; }

  size_t handle_count() const;
};
} // namespace kirino::broadcast
