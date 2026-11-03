// SPDX-License-Identifier: MPL-2.0
#include "video_budget.hpp"
#include "api/status_boundary.hpp"
#include <algorithm>
#include <cassert>
#include <limits>

using namespace kirino::decode;

namespace {
size_t &counter(KirinoVideoUsage &u, VideoStorage k) {
  switch (k) {
  case VideoStorage::image:
    return u.image_bytes;
  case VideoStorage::workspace:
    return u.workspace_bytes;
  case VideoStorage::cache:
    return u.cache_bytes;
  }
}

size_t total(const KirinoVideoUsage &u) {
  return u.image_bytes + u.workspace_bytes + u.cache_bytes;
}
} // namespace

VideoLease::VideoLease(std::shared_ptr<VideoBudgetState> state, VideoStorage kind, size_t bytes,
                       size_t images)
    : state_(std::move(state)), kind_(kind) {
  std::lock_guard lock(state_->mutex);
  auto &u = state_->used;
  if (images > state_->limits.max_images - u.images ||
      bytes > state_->limits.max_bytes - total(u) ||
      (images && bytes > state_->limits.max_image_bytes * images))
    throw kirino::api::Error{KIRINO_LIMIT};
  bytes_ = bytes;
  images_ = images;
  counter(u, kind_) += bytes;
  u.images += images;
  if (kind_ == VideoStorage::cache)
    u.cache_images += images;
  u.peak_bytes = std::max(u.peak_bytes, total(u));
}

VideoLease::~VideoLease() {
  std::lock_guard lock(state_->mutex);
  auto &u = state_->used;
  assert(bytes_ <= counter(u, kind_) && images_ <= u.images);
  counter(u, kind_) -= bytes_;
  u.images -= images_;
  if (kind_ == VideoStorage::cache)
    u.cache_images -= images_;
}

bool VideoLease::resize(size_t bytes) {
  std::lock_guard lock(state_->mutex);
  auto &u = state_->used;
  if ((images_ && bytes > state_->limits.max_image_bytes * images_) ||
      (bytes > bytes_ && bytes - bytes_ > state_->limits.max_bytes - total(u)))
    return false;
  auto &current = counter(u, kind_);
  current = current - bytes_ + bytes;
  bytes_ = bytes;
  u.peak_bytes = std::max(u.peak_bytes, total(u));
  return true;
}

std::shared_ptr<VideoBudgetState> kirino::decode::video_budget_state(KirinoVideoBudget *b) {
  return b ? b->state : std::make_shared<VideoBudgetState>(kirino_video_default_limits());
}

extern "C" {
KirinoVideoLimits kirino_video_default_limits() {
  constexpr size_t image = video_image_bound(7680, 4320);
  constexpr size_t images = 2u * (32u + 3u + 2u + 1u);
  /* The slot count covers two generations of small pictures. The byte total is
   * the actual memory bound: sixteen 8K envelopes, about 2 GiB, which covers
   * one 8K generation plus the session's pending and retained video. */
  constexpr size_t bytes = 16u * image;
  return {image, bytes, images};
}

KirinoStatus kirino_video_budget_create(const KirinoVideoLimits *limits, KirinoVideoBudget **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  auto l = limits ? *limits : kirino_video_default_limits();
  if (!l.max_image_bytes || !l.max_bytes || !l.max_images || l.max_image_bytes > l.max_bytes ||
      l.max_images > std::numeric_limits<size_t>::max() / l.max_image_bytes)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    auto b = std::make_unique<KirinoVideoBudget>();
    b->state = std::make_shared<VideoBudgetState>(l);
    *out = b.release();
    return KIRINO_OK;
  });
}

void kirino_video_budget_retain(KirinoVideoBudget *b) {
  if (b)
    ++b->references;
}

void kirino_video_budget_release(KirinoVideoBudget *b) {
  if (b && --b->references == 0)
    delete b;
}

void kirino_video_budget_usage(const KirinoVideoBudget *b, KirinoVideoUsage *out) {
  if (!out)
    return;
  *out = {};
  if (!b)
    return;
  std::lock_guard lock(b->state->mutex);
  *out = b->state->used;
}
}
