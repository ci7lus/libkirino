// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <cstdlib>
#include <new>

namespace allocation_failure {
inline std::atomic<size_t> next_size{0}, skip_matches{0}, match_count{0};
inline void (*on_allocate)(void *, size_t) = nullptr;
inline void (*on_deallocate)(void *) = nullptr;

inline void allocated(void *value, size_t bytes) {
  if (on_allocate)
    on_allocate(value, bytes);
}

inline void deallocate(void *value) noexcept {
  std::free(value);
  if (on_deallocate)
    on_deallocate(value);
}

inline void arm(size_t bytes, size_t skip = 0) {
  next_size = bytes;
  skip_matches = skip;
  match_count = 0;
}

inline void maybe_fail(size_t bytes) {
  if (bytes && next_size.load() == bytes) {
    ++match_count;
    if (skip_matches.load())
      --skip_matches;
    else {
      auto expected = bytes;
      if (next_size.compare_exchange_strong(expected, 0))
        throw std::bad_alloc{};
    }
  }
}

inline void *allocate(size_t bytes) {
  maybe_fail(bytes);
  if (auto value = std::malloc(bytes ? bytes : 1)) {
    allocated(value, bytes);
    return value;
  }
  throw std::bad_alloc{};
}

inline void *allocate_aligned(size_t bytes, size_t alignment) {
  maybe_fail(bytes);
  void *value = nullptr;
  if (!::posix_memalign(&value, alignment, bytes ? bytes : 1)) {
    allocated(value, bytes);
    return value;
  }
  throw std::bad_alloc{};
}
} // namespace allocation_failure

void *operator new(size_t bytes) { return allocation_failure::allocate(bytes); }

void *operator new[](size_t bytes) { return allocation_failure::allocate(bytes); }

void operator delete(void *value) noexcept { allocation_failure::deallocate(value); }

void operator delete[](void *value) noexcept { allocation_failure::deallocate(value); }

void *operator new(size_t bytes, std::align_val_t alignment) {
  return allocation_failure::allocate_aligned(bytes, static_cast<size_t>(alignment));
}

void *operator new[](size_t bytes, std::align_val_t alignment) {
  return allocation_failure::allocate_aligned(bytes, static_cast<size_t>(alignment));
}

void operator delete(void *value, std::align_val_t) noexcept {
  allocation_failure::deallocate(value);
}

void operator delete[](void *value, std::align_val_t) noexcept {
  allocation_failure::deallocate(value);
}
