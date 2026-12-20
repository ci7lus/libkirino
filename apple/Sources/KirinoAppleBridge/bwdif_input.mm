// SPDX-License-Identifier: MPL-2.0
#include "bwdif_input.hpp"
#include "deinterlace/planar.hpp"
#include "pixel_buffer.hpp"
#include "video_backing.hpp"
#include <algorithm>
#include <cstring>

namespace kirino::apple {
namespace {
using Lease = std::shared_ptr<decode::VideoLease>;

// A crop, a different decoder alignment or a separate allocation per plane
// must not change the interpretation of earlier frames in the Metal window.
bool copy_plane(const AVFrame *frame, int plane, size_t width, size_t rows, uint8_t *out) {
  const auto *src = frame->data[plane];
  const auto stride = ptrdiff_t(frame->linesize[plane]);
  auto *storage = src ? av_frame_get_plane_buffer(frame, plane) : nullptr;
  if (!storage || storage->size < width || size_t(std::abs(stride)) < width)
    return false;
  const auto offset = uintptr_t(src) - uintptr_t(storage->data);
  const auto span = (rows - 1) * size_t(std::abs(stride));
  if (offset > storage->size - width ||
      span > (stride < 0 ? offset : storage->size - width - offset))
    return false;
  if (stride == ptrdiff_t(width)) {
    std::memcpy(out, src, width * rows);
  } else {
    for (size_t row = 0; row < rows; ++row)
      std::memcpy(out + row * width, src + ptrdiff_t(row) * stride, width);
  }
  return true;
}
} // namespace

struct BwdifInputs::Slot {
  Lease reservation;
  id<MTLBuffer> buffer = nil;
};

KirinoStatus BwdifInputs::copy(const KirinoFrame &frame,
                               const std::shared_ptr<decode::VideoBudgetState> &budget,
                               CVPixelBufferRef *out, KirinoAppleFailureDetail *failure) {
  const auto &v = frame.view;
  const size_t width = v.width, height = v.height;
  const size_t luma = width * height, bytes = luma + luma / 2;
  // Only this converter can acquire a slot. The pixel's release callback
  // drops its reference after both the last interval and the GPU window retire it.
  auto it = std::find_if(window.begin(), window.end(),
                         [](const auto &slot) { return slot.use_count() <= 1; });
  if (it == window.end())
    return KIRINO_AGAIN;

  struct Owner {
    Lease wrapper;
    std::shared_ptr<Slot> slot;
  };

  auto owner = std::make_unique<Owner>();
  auto status = reserve_video(budget, decode::VideoStorage::workspace, video_wrapper_bytes, 0,
                              owner->wrapper);
  if (status != KIRINO_OK)
    return status;
  if (!*it) {
    auto slot = std::make_shared<Slot>();
    const auto bound = video_image_bound(width, height);
    KirinoAppleLimitDetail ignored{};
    auto &limit = failure ? failure->limit : ignored;
    status =
        reserve_video(budget, decode::VideoStorage::cache, bound, 1, slot->reservation, &limit);
    if (status != KIRINO_OK)
      return status;
    auto device = kd::device();
    if (!device)
      return KIRINO_UNSUPPORTED;
    slot->buffer = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!slot->buffer || !slot->buffer.contents)
      return KIRINO_NO_MEMORY;
    const size_t actual = slot->buffer.allocatedSize;
    if (actual < bytes || actual > bound || !slot->reservation->resize(actual))
      return exceed(limit, KIRINO_APPLE_BUDGET_IMAGE_BOUND, KIRINO_MEDIA_VIDEO, bound, {}, actual);
    *it = std::move(slot);
  }
  owner->slot = *it;
  auto buffer = owner->slot->buffer;
  if (buffer.length != bytes)
    return KIRINO_INVALID_DATA;
  auto *base = static_cast<uint8_t *>(buffer.contents);
  void *planes[] = {base, base + luma, base + luma + luma / 4};
  size_t widths[] = {width, width / 2, width / 2};
  size_t heights[] = {height, height / 2, height / 2};
  for (int plane = 0; plane < 3; ++plane)
    if (!copy_plane(frame.native, plane, widths[plane], heights[plane],
                    static_cast<uint8_t *>(planes[plane])))
      return KIRINO_INVALID_DATA;

  const auto format = v.colour_range == KIRINO_RANGE_FULL
                          ? kCVPixelFormatType_420YpCbCr8PlanarFullRange
                          : kCVPixelFormatType_420YpCbCr8Planar;
  auto cv = CVPixelBufferCreateWithPlanarBytes(
      nullptr, width, height, format, nullptr, 0, 3, planes, widths, heights, widths,
      [](void *ref, const void *, size_t, size_t, const void *[]) {
        delete static_cast<Owner *>(ref);
      },
      owner.get(), nullptr, out);
  if (cv != kCVReturnSuccess)
    return pixel_failure(failure, cv, KIRINO_NO_MEMORY);
  owner.release();
  CVBufferSetAttachment(*out, kd::planar_key(), (__bridge CFTypeRef)buffer,
                        kCVAttachmentMode_ShouldNotPropagate);
  return KIRINO_OK;
}
} // namespace kirino::apple
