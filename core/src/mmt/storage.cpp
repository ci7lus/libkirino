// SPDX-License-Identifier: MPL-2.0
#include "storage.hpp"
#include "api/status_boundary.hpp"
#include <algorithm>
#include <cassert>
#include <limits>

namespace kirino::mmt {
struct alignas(std::max_align_t) ParserStorage::Block {
  size_t span;
  Block *previous, *next;
  bool free;
};

ParserStorage::ParserStorage(std::shared_ptr<const Reservation> reservation, size_t capacity,
                             size_t blocks)
    : reservation_(std::move(reservation)), capacity_(capacity), max_blocks_(blocks) {
  storage_ = ::operator new(capacity_, std::align_val_t{alignof(Block)});
  first_ = new (storage_) Block{capacity_, nullptr, nullptr, true};
}

ParserStorage::~ParserStorage() {
  assert(usage_.live_blocks == 0);
  ::operator delete(storage_, std::align_val_t{alignof(Block)});
}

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
    auto reservation = budget.reserve(StorageKind::parser, owner_bytes + capacity);
    out = std::shared_ptr<ParserStorage>(new ParserStorage(std::move(reservation), capacity,
                                                           budget.limits().max_parser_allocations));
    return KIRINO_OK;
  });
}

StorageUsage ParserStorage::usage() const {
  std::lock_guard lock(mutex_);
  return usage_;
}

void *ParserStorage::do_allocate(size_t bytes, size_t alignment) {
  std::lock_guard lock(mutex_);
  if (usage_.live_blocks >= max_blocks_ || bytes > capacity_ || alignment > capacity_)
    throw kirino::api::Error{KIRINO_LIMIT};
  alignment = std::max(alignment, alignof(void *));
  constexpr auto prefix = sizeof(Block) + sizeof(Block *);
  constexpr auto minimum_block = prefix + alignof(Block);
  for (auto *block = first_; block; block = block->next) {
    if (!block->free)
      continue;
    const auto start = reinterpret_cast<uintptr_t>(block);
    const auto padding = (alignment - ((start + prefix) & (alignment - 1))) & (alignment - 1);
    if (prefix > block->span || padding > block->span - prefix ||
        bytes > block->span - prefix - padding)
      continue;
    const auto used = prefix + padding + bytes;
    const auto tail = (alignof(Block) - (used % alignof(Block))) % alignof(Block);
    if (tail <= block->span - used && block->span - used - tail >= minimum_block) {
      const auto split_bytes = used + tail;
      auto *split = new (reinterpret_cast<void *>(start + split_bytes))
          Block{block->span - split_bytes, block, block->next, true};
      if (split->next)
        split->next->previous = split;
      block->next = split;
      block->span = split_bytes;
    }
    block->free = false;
    const auto data = start + prefix + padding;
    reinterpret_cast<Block **>(data)[-1] = block;
    usage_.occupied_bytes += block->span;
    ++usage_.live_blocks;
    usage_.peak_occupied_bytes = std::max(usage_.peak_occupied_bytes, usage_.occupied_bytes);
    return reinterpret_cast<void *>(data);
  }
  throw kirino::api::Error{KIRINO_LIMIT};
}

void ParserStorage::do_deallocate(void *data, size_t, size_t) {
  std::lock_guard lock(mutex_);
  auto *block = reinterpret_cast<Block **>(data)[-1];
  assert(!block->free);
  usage_.occupied_bytes -= block->span;
  --usage_.live_blocks;
  block->free = true;
  if (block->next && block->next->free) {
    auto *next = block->next;
    block->span += next->span;
    block->next = next->next;
    if (block->next)
      block->next->previous = block;
  }
  if (block->previous && block->previous->free) {
    auto *previous = block->previous;
    previous->span += block->span;
    previous->next = block->next;
    if (previous->next)
      previous->next->previous = previous;
  }
}
} // namespace kirino::mmt
