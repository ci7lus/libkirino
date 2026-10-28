// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstdlib>
#include <new>

namespace allocation_failure {
inline std::atomic<size_t> next_size{0};

inline void *allocate(size_t bytes) {
  auto expected = bytes;
  if (bytes && next_size.compare_exchange_strong(expected, 0))
    throw std::bad_alloc{};
  if (auto value = std::malloc(bytes ? bytes : 1))
    return value;
  throw std::bad_alloc{};
}
} // namespace allocation_failure

void *operator new(size_t bytes) { return allocation_failure::allocate(bytes); }

void *operator new[](size_t bytes) { return allocation_failure::allocate(bytes); }

void operator delete(void *value) noexcept { std::free(value); }

void operator delete[](void *value) noexcept { std::free(value); }
