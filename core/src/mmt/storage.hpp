// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/sample.hpp"
#include <memory_resource>
#include <mutex>

namespace kirino::mmt {
struct StorageUsage {
  size_t occupied_bytes = 0, live_blocks = 0, peak_occupied_bytes = 0;
};

class ParserStorage final : public std::pmr::memory_resource {
  struct Block;
  std::shared_ptr<const Reservation> reservation_;
  void *storage_ = nullptr;
  const size_t capacity_, max_blocks_;
  Block *first_ = nullptr;
  mutable std::mutex mutex_;
  StorageUsage usage_;
  ParserStorage(std::shared_ptr<const Reservation>, size_t, size_t);
  void *do_allocate(size_t, size_t) override;
  void do_deallocate(void *, size_t, size_t) override;

  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }

public:
  ~ParserStorage() override;
  static KirinoStatus create(Budget &, std::shared_ptr<ParserStorage> &, size_t capacity = 0);
  StorageUsage usage() const;

  size_t capacity() const { return capacity_; }
};
} // namespace kirino::mmt
