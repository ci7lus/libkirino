// SPDX-License-Identifier: MPL-2.0
#include "packet_store.hpp"
#include <algorithm>
#include <cstring>

namespace kirino::dvr {
Page::Page(size_t bytes, const std::shared_ptr<Budget> &budget)
    : lease(budget->reserve(bytes + sizeof(Page))), size(bytes),
      data(std::make_unique<uint8_t[]>(bytes)) {}

BytePageRing::BytePageRing(size_t capacity, std::shared_ptr<Budget> budget)
    : capacity_(capacity), budget_(std::move(budget)) {
  if (!capacity_)
    throw api::Error{KIRINO_INVALID_DATA};
  auto slots = 1 + (capacity_ - 1) / page_size;
  if (slots > SIZE_MAX / sizeof(std::shared_ptr<Page>))
    throw api::Error{KIRINO_INVALID_DATA};
  metadata_ = budget_->reserve(slots * sizeof(std::shared_ptr<Page>));
  pages_.resize(slots);
}

void BytePageRing::append(std::span<const uint8_t> bytes, uint64_t offset) {
  if (bytes.size() > UINT64_MAX - offset || (started_ && offset != end_))
    throw api::Error{KIRINO_INVALID_DATA};
  if (!started_) {
    origin_ = begin_ = end_ = offset;
    started_ = true;
  }
  while (!bytes.empty()) {
    auto position = physical(end_);
    auto slot = position / page_size;
    auto within = position % page_size;
    auto size = std::min(page_size, capacity_ - slot * page_size);
    auto &page = pages_[slot];
    if (!page || page.use_count() > 1) {
      auto replacement = std::make_shared<Page>(size, budget_);
      if (page)
        std::memcpy(replacement->data.get(), page->data.get(), size);
      page = std::move(replacement);
    }
    auto n = std::min(bytes.size(), size - within);
    std::memcpy(page->data.get() + within, bytes.data(), n);
    end_ += n;
    begin_ = end_ - origin_ > capacity_ ? end_ - capacity_ : origin_;
    bytes = bytes.subspan(n);
  }
}

size_t BytePageRing::copy(uint64_t offset, std::span<uint8_t> output) const {
  if (offset < begin_ || offset >= end_)
    return 0;
  auto count = size_t(std::min<uint64_t>(output.size(), end_ - offset));
  size_t done = 0;
  while (done < count) {
    auto position = physical(offset + done);
    const auto &page = pages_[position / page_size];
    auto within = position % page_size;
    auto n = std::min(count - done, page->size - within);
    std::memcpy(output.data() + done, page->data.get() + within, n);
    done += n;
  }
  return done;
}

std::shared_ptr<const Page> BytePageRing::page_at(uint64_t offset) const {
  return offset < begin_ || offset >= end_ ? nullptr : pages_[physical(offset) / page_size];
}
} // namespace kirino::dvr
