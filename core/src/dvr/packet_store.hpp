// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "budget.hpp"
#include <cstdint>
#include <span>
#include <vector>

namespace kirino::dvr {
struct Page {
  std::shared_ptr<Lease> lease;
  const size_t size;
  std::unique_ptr<uint8_t[]> data;
  Page(size_t bytes, const std::shared_ptr<Budget> &budget);
};

class BytePageRing {
  static constexpr size_t page_size = 188 * 64;
  const size_t capacity_;
  std::shared_ptr<Budget> budget_;
  std::shared_ptr<Lease> metadata_;
  std::vector<std::shared_ptr<Page>> pages_;
  uint64_t origin_ = 0, begin_ = 0, end_ = 0;
  bool started_ = false;

  size_t physical(uint64_t offset) const { return size_t((offset - origin_) % capacity_); }

public:
  BytePageRing(size_t capacity, std::shared_ptr<Budget>);
  void append(std::span<const uint8_t>, uint64_t absolute_offset);
  size_t copy(uint64_t absolute_offset, std::span<uint8_t>) const;
  std::shared_ptr<const Page> page_at(uint64_t absolute_offset) const;

  uint64_t begin() const { return begin_; }

  uint64_t end() const { return end_; }

  size_t capacity_bytes() const { return capacity_; }
};
} // namespace kirino::dvr
