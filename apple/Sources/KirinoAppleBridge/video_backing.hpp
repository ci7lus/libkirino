// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "decode/video_budget.hpp"
#include "limit_detail.hpp"
#include <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>

@interface KirinoVideoBacking : NSObject {
@public
  KirinoFrame *frame;
  CVPixelBufferRef pixel;
  std::shared_ptr<kirino::decode::VideoLease> image;
  std::shared_ptr<kirino::decode::VideoLease> wrapper;
  std::shared_ptr<kirino::decode::VideoBudgetState> budget;
  std::mutex mutex;
  size_t allocated;
}
@end

namespace kirino::apple {
inline constexpr size_t video_wrapper_bytes = 16 * 1024;
using kirino::decode::video_image_bound;

inline size_t video_image_bytes(CVPixelBufferRef pixel) {
  auto surface = CVPixelBufferGetIOSurface(pixel);
  return surface ? IOSurfaceGetAllocSize(surface) : CVPixelBufferGetDataSize(pixel);
}

KirinoStatus wrap_video_backing(CVPixelBufferRef, const KirinoFrame *,
                                std::shared_ptr<kirino::decode::VideoLease>,
                                const std::shared_ptr<kirino::decode::VideoBudgetState> &,
                                CVPixelBufferRef *);
std::shared_ptr<kirino::decode::VideoBudgetState> video_backing_budget(CVPixelBufferRef);

inline KirinoStatus reserve_video(const std::shared_ptr<kirino::decode::VideoBudgetState> &budget,
                                  kirino::decode::VideoStorage kind, size_t bytes, size_t images,
                                  std::shared_ptr<kirino::decode::VideoLease> &out,
                                  KirinoAppleLimitDetail *limit = nullptr) {
  if (images && bytes > budget->limits.max_image_bytes * images) {
    if (limit)
      exceed(*limit, KIRINO_APPLE_BUDGET_IMAGE_BOUND, KIRINO_MEDIA_VIDEO,
             budget->limits.max_image_bytes * images, {}, bytes);
    return KIRINO_LIMIT;
  }
  try {
    out = std::make_shared<kirino::decode::VideoLease>(budget, kind, bytes, images);
  } catch (const kirino::api::Error &error) {
    return error.status == KIRINO_LIMIT ? KIRINO_AGAIN : error.status;
  }
  return KIRINO_OK;
}
} // namespace kirino::apple
