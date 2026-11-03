// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <kirino/video_budget.h>
#include <memory>
#include <mutex>

namespace kirino::decode {
inline constexpr size_t video_image_bound(size_t width, size_t height) {
  return ((width + 127) / 128 * 128) * ((height + 63) / 64 * 64) * 4 + 512;
}
enum class VideoStorage { image, workspace, cache };

struct VideoBudgetState {
  const KirinoVideoLimits limits;
  mutable std::mutex mutex;
  KirinoVideoUsage used{};

  explicit VideoBudgetState(KirinoVideoLimits l) : limits(l) {}
};

class VideoLease {
  std::shared_ptr<VideoBudgetState> state_;
  VideoStorage kind_ = VideoStorage::image;
  size_t bytes_ = 0, images_ = 0;

public:
  VideoLease(std::shared_ptr<VideoBudgetState>, VideoStorage, size_t, size_t = 0);
  ~VideoLease();
  VideoLease(const VideoLease &) = delete;
  VideoLease &operator=(const VideoLease &) = delete;
  bool resize(size_t);

  size_t bytes() const { return bytes_; }
};

std::shared_ptr<VideoBudgetState> video_budget_state(KirinoVideoBudget *);
} // namespace kirino::decode

struct KirinoVideoBudget {
  std::atomic<unsigned> references{1};
  std::shared_ptr<kirino::decode::VideoBudgetState> state;
};
