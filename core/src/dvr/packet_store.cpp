// SPDX-License-Identifier: MPL-2.0
#include "packet_store.hpp"
#include <algorithm>
#include <cstring>

namespace kirino::dvr {
Page::Page(size_t bytes, const std::shared_ptr<Budget> &budget, std::shared_ptr<Lease> credit)
    : lease(credit ? std::move(credit)
                   : budget->reserve(bytes + sizeof(Page), LeaseKind::storage,
                                     AllocationDomain::history)),
      size(bytes), data(std::make_unique<uint8_t[]>(bytes)) {
  lease->commit();
}

BytePageRing::BytePageRing(size_t capacity, std::shared_ptr<Budget> budget)
    : capacity_(capacity), budget_(std::move(budget)) {
  if (!capacity_)
    throw api::Error{KIRINO_INVALID_DATA};
  auto slots = 1 + (capacity_ - 1) / page_size;
  if (slots > SIZE_MAX / sizeof(std::shared_ptr<Page>))
    throw api::Error{KIRINO_INVALID_DATA};
  metadata_ = budget_->reserve(slots * sizeof(std::shared_ptr<Page>), LeaseKind::storage,
                               AllocationDomain::history);
  pages_.resize(slots);
}

void BytePageRing::start_at(uint64_t offset) {
  if (started_)
    throw api::Error{KIRINO_INVALID_DATA};
  origin_ = begin_ = end_ = offset;
  started_ = true;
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
      auto credit = page ? page->replacement : nullptr;
      if (page && !credit)
        credit = budget_->reserve(size + sizeof(Page), LeaseKind::reservation);
      auto replacement = std::make_shared<Page>(size, budget_, std::move(credit));
      if (page) {
        std::memcpy(replacement->data.get(), page->data.get(), size);
        replacement->lease->exchange_domains(*page->lease);
        page->replacement.reset();
      }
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

size_t BytePageRing::pin_capacity(uint64_t begin, uint64_t end) const {
  if (begin < begin_ || end > end_ || end <= begin)
    throw api::Error{KIRINO_INVALID_DATA};
  size_t bytes = 0;
  auto first_slot = physical(begin) / page_size;
  bool first = true;
  for (auto at = begin; at < end;) {
    auto p = physical(at);
    auto slot = p / page_size;
    const auto &page = pages_[slot];
    auto n = std::min(uint64_t(page->size - p % page_size), end - at);
    if (first || slot != first_slot)
      bytes += page->size;
    first = false;
    at += n;
  }
  return bytes;
}

std::vector<PageSlice> BytePageRing::pin(uint64_t begin, uint64_t end) {
  (void)pin_capacity(begin, end);
  std::vector<PageSlice> result;
  result.reserve(size_t((end - begin) / page_size + 2));
  try {
    for (auto at = begin; at < end;) {
      auto p = physical(at);
      auto page = pages_[p / page_size];
      auto n = size_t(std::min(uint64_t(page->size - p % page_size), end - at));
      if (!page->replacement)
        page->replacement = budget_->reserve(page->size + sizeof(Page), LeaseKind::reservation);
      result.push_back({page, p % page_size, n, at});
      ++page->pins;
      at += n;
    }
  } catch (...) {
    for (auto &slice : result)
      unpin(slice);
    throw;
  }
  return result;
}

void BytePageRing::unpin(PageSlice &slice) {
  if (!slice.page)
    return;
  if (--slice.page->pins == 0)
    slice.page->replacement.reset();
  slice.page.reset();
}

} // namespace kirino::dvr
