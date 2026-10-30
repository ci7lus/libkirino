// SPDX-License-Identifier: MPL-2.0
#include "storage.hpp"
#include "api/status_boundary.hpp"
#include <algorithm>
#include <cassert>
#include <limits>

namespace kirino::mmt {
namespace {
template <class T> struct OwnerAllocator {
  using value_type = T;
  std::shared_ptr<Reservation> owner;

  explicit OwnerAllocator(std::shared_ptr<Reservation> value) : owner(std::move(value)) {}

  template <class U> OwnerAllocator(const OwnerAllocator<U> &other) : owner(other.owner) {}

  T *allocate(size_t count) {
    if (count > 256 / sizeof(T))
      throw api::Error{KIRINO_LIMIT};
    return std::allocator<T>{}.allocate(count);
  }

  void deallocate(T *pointer, size_t count) noexcept {
    std::allocator<T>{}.deallocate(pointer, count);
  }

  template <class U> bool operator==(const OwnerAllocator<U> &other) const noexcept {
    return owner == other.owner;
  }
};
} // namespace

struct ParserStorage::Block {
  void *base;
  size_t size, alignment, charge;
};

ParserStorage::ParserStorage(Budget budget, std::shared_ptr<Reservation> reservation,
                             size_t capacity, size_t blocks)
    : budget_(std::move(budget)), reservation_(std::move(reservation)),
      owner_bytes_(sizeof(ParserStorage) + 512), capacity_(capacity), max_blocks_(blocks) {}

ParserStorage::~ParserStorage() { assert(usage_.live_blocks == 0); }

KirinoStatus ParserStorage::create(Budget &budget, std::shared_ptr<ParserStorage> &out,
                                   size_t requested) {
  out.reset();
  return kirino::api::boundary([&] {
    constexpr size_t owner_bytes = sizeof(ParserStorage) + 512;
    const auto maximum = budget.limits().parser.bytes;
    if (maximum < owner_bytes + 256)
      return KIRINO_LIMIT;
    const auto capacity = requested ? requested : maximum - owner_bytes;
    if (capacity < 256 || capacity > maximum - owner_bytes ||
        capacity > size_t(std::numeric_limits<ptrdiff_t>::max()))
      return KIRINO_LIMIT;
    auto reservation = budget.reserve_parser_storage(owner_bytes);
    out = std::shared_ptr<ParserStorage>(
        new ParserStorage(budget, reservation, capacity, budget.limits().max_parser_allocations),
        std::default_delete<ParserStorage>{}, OwnerAllocator<ParserStorage>{reservation});
    return KIRINO_OK;
  });
}

StorageUsage ParserStorage::usage() const {
  std::lock_guard lock(mutex_);
  return usage_;
}

void *ParserStorage::do_allocate(size_t bytes, size_t alignment) {
  if (!alignment || (alignment & (alignment - 1)))
    throw api::Error{KIRINO_LIMIT};
  alignment = std::max(alignment, alignof(Block));
  if (alignment > SIZE_MAX - sizeof(Block))
    throw api::Error{KIRINO_LIMIT};
  const auto prefix = (sizeof(Block) + alignment - 1) & ~(alignment - 1);
  if (bytes > SIZE_MAX - prefix || prefix + bytes > SIZE_MAX - 256)
    throw api::Error{KIRINO_LIMIT};
  const auto size = prefix + bytes, charge = size + 256;
  std::lock_guard lock(mutex_);
  if (usage_.live_blocks >= max_blocks_ || charge > capacity_ - usage_.occupied_bytes)
    throw api::Error{KIRINO_LIMIT};
  const auto old_charge = owner_bytes_ + usage_.occupied_bytes;
  budget_.grow_parser_storage(*reservation_, old_charge + charge);
  void *base;
  try {
    base = ::operator new(size, std::align_val_t{alignment});
  } catch (...) {
    budget_.shrink_parser_storage(*reservation_, old_charge);
    throw;
  }
  auto *result = static_cast<std::byte *>(base) + prefix;
  new (result - sizeof(Block)) Block{base, size, alignment, charge};
  usage_.occupied_bytes += charge;
  ++usage_.live_blocks;
  usage_.peak_occupied_bytes = std::max(usage_.peak_occupied_bytes, usage_.occupied_bytes);
  return result;
}

void ParserStorage::do_deallocate(void *data, size_t, size_t) {
  std::lock_guard lock(mutex_);
  auto *block = reinterpret_cast<Block *>(static_cast<std::byte *>(data) - sizeof(Block));
  const auto allocation = *block;
  block->~Block();
  ::operator delete(allocation.base, std::align_val_t{allocation.alignment});
  usage_.occupied_bytes -= allocation.charge;
  --usage_.live_blocks;
  budget_.shrink_parser_storage(*reservation_, owner_bytes_ + usage_.occupied_bytes);
}
} // namespace kirino::mmt
