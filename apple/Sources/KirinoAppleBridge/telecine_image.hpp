// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "api/frame_internal.hpp"
#include "decode/telecine.hpp"
#include "pixel_buffer.hpp"
#include <climits>
#include <cstring>

namespace kirino::apple {
// A borrowed picture is only inspected while its decoder frame is retained.
// VideoToolbox addresses are valid only during the read lock.
class TelecineImage {
  CVPixelBufferRef locked = nullptr;
  telecine::Picture data{};

public:
  TelecineImage() = default;
  TelecineImage(const TelecineImage &) = delete;
  TelecineImage &operator=(const TelecineImage &) = delete;

  ~TelecineImage() {
    if (locked)
      CVPixelBufferUnlockBaseAddress(locked, kCVPixelBufferLock_ReadOnly);
  }

  const telecine::Picture &picture() const { return data; }

  bool read(const KirinoFrame &frame) {
    const auto &v = frame.view;
    if (v.width <= 0 || v.width % 2 || v.height <= 0 || v.height % 4 || !frame.native)
      return false;
    if (v.hardware) {
      auto pixel = reinterpret_cast<CVPixelBufferRef>(frame.native->data[3]);
      if (!pixel || CVPixelBufferGetPlaneCount(pixel) != 2)
        return false;
      auto format = CVPixelBufferGetPixelFormatType(pixel);
      if ((format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
           format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
          CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return false;
      locked = pixel;
      data.count = 2;
    } else {
      data.count = v.pixel_format == KIRINO_PIXEL_YUV420P ? 3 : 2;
      if (!v.planes || v.plane_count != data.count)
        return false;
    }
    for (size_t i = 0; i < data.count; ++i) {
      auto &p = data.planes[i];
      p.width = i && data.count == 3 ? v.width / 2 : v.width;
      p.height = i ? v.height / 2 : v.height;
      if (locked) {
        auto stride = CVPixelBufferGetBytesPerRowOfPlane(locked, i);
        if (stride > size_t(INT_MAX / p.height) ||
            CVPixelBufferGetWidthOfPlane(locked, i) != size_t(v.width >> i) ||
            CVPixelBufferGetHeightOfPlane(locked, i) != size_t(p.height))
          return false;
        p.data = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(locked, i));
        p.stride = int(stride);
      } else {
        const auto &plane = v.planes[i];
        if (plane.stride <= 0 || plane.stride > INT_MAX / p.height ||
            plane.size < size_t(plane.stride) * p.height)
          return false;
        p.data = plane.data;
        p.stride = plane.stride;
      }
      if (!p.data || p.stride < p.width)
        return false;
    }
    return true;
  }
};

// Assemble one film picture directly in the presentation buffer. Only
// split pictures can require a choice between two different inputs.
inline KirinoStatus weave(CVPixelBufferRef out, const KirinoFrame &a, const KirinoFrame &b,
                          KirinoAppleFailureDetail *failure) {
  TelecineImage first, second;
  if (a.view.width != b.view.width || a.view.height != b.view.height ||
      a.view.pixel_format != b.view.pixel_format || !first.read(a) || (&a != &b && !second.read(b)))
    return KIRINO_IO_ERROR;
  const auto &left = first.picture();
  const auto &right = &a == &b ? left : second.picture();
  const bool bottom = a.view.field_order == KIRINO_FIELD_BOTTOM_FIRST;
  const auto fields = &a == &b ? telecine::Fields::both : telecine::choose(left, right, bottom);
  auto cv = CVPixelBufferLockBaseAddress(out, 0);
  if (cv != kCVReturnSuccess)
    return pixel_failure(failure, cv, KIRINO_IO_ERROR);
  for (size_t i = 0; i < 2; ++i) {
    auto *dst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(out, i));
    auto stride = CVPixelBufferGetBytesPerRowOfPlane(out, i);
    const bool planar = i == 1 && left.count == 3;
    for (int y = 0; y < left.planes[i].height; ++y) {
      const bool later = y % 2 == bottom;
      const bool repair =
          fields != telecine::Fields::both && later != (fields == telecine::Fields::later);
      const auto &source = later ? right : left;
      const auto &plane = source.planes[i];
      auto *src = plane.data + y * plane.stride;
      if (repair) {
        const auto &kept = later ? left : right;
        telecine::interpolate(kept.planes[i], plane, y, dst, planar ? 2 : 1);
        if (planar)
          telecine::interpolate(kept.planes[2], source.planes[2], y, dst + 1, 2);
      } else if (planar) {
        auto *cr = source.planes[2].data + y * source.planes[2].stride;
        for (int x = 0; x < a.view.width / 2; ++x) {
          dst[2 * x] = src[x];
          dst[2 * x + 1] = cr[x];
        }
      } else {
        std::memcpy(dst, src, a.view.width);
      }
      dst += stride;
    }
  }
  cv = CVPixelBufferUnlockBaseAddress(out, 0);
  return cv == kCVReturnSuccess ? KIRINO_OK : pixel_failure(failure, cv, KIRINO_IO_ERROR);
}
} // namespace kirino::apple
