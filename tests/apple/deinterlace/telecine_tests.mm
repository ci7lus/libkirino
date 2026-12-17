// SPDX-License-Identifier: MPL-2.0
#include "api/frame_internal.hpp"
#include "check.hpp"
#include "inverse_telecine.hpp"
#include "pixel_buffer.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <vector>

namespace {
using kirino::apple::InverseTelecine;
constexpr int width = 80, height = 48;

uint8_t sample(int id, int plane, int x, int y) {
  return uint8_t(24 + (id * 53 + plane * 29 + x + y / 4) % 192);
}

void fill(uint8_t *data, int stride, int p, bool nv12, bool bottom, int first, int last) {
  for (int y = 0; y < (p ? height / 2 : height); ++y) {
    int id = (y % 2 == bottom) ? first : last;
    for (int x = 0; x < (p && !nv12 ? width / 2 : width); ++x) {
      const bool uv = p && nv12;
      data[y * stride + x] = sample(id, uv ? 1 + x % 2 : p, uv ? x / 2 : x, y);
    }
  }
}

InverseTelecine::Frame input(int n, int first, int last, bool bottom, bool hardware) {
  InverseTelecine::Frame f(new KirinoFrame, kirino_frame_release);
  auto &v = f->view;
  v.kind = KIRINO_MEDIA_VIDEO;
  v.bit_depth = 8;
  v.width = width;
  v.height = height;
  v.field_order = bottom ? KIRINO_FIELD_BOTTOM_FIRST : KIRINO_FIELD_TOP_FIRST;
  v.colour_range = KIRINO_RANGE_FULL;
  v.colour_matrix = v.colour_primaries = v.colour_transfer = 1;
  v.sar_num = 4;
  v.sar_den = 3;
  v.epoch = 5;
  v.format_id = 2;
  v.pts = {90000 + 3003 * n, 90000, v.epoch, true};
  v.duration = {3003, 90000, v.epoch, true};
  v.hardware = hardware;
  f->native = av_frame_alloc();
  CHECK(f->native);
  f->native->width = width;
  f->native->height = height;
  if (hardware) {
    // Exercise the VideoToolbox surface path without relying on an encoder.
    v.pixel_format = KIRINO_PIXEL_HARDWARE;
    f->native->format = AV_PIX_FMT_VIDEOTOOLBOX;
    CVPixelBufferRef pixel = nullptr;
    CHECK_EQ(kirino::apple::create_pixel_buffer(
                 width, height, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, &pixel, nullptr),
             KIRINO_OK);
    f->native->data[3] = reinterpret_cast<uint8_t *>(pixel);
    f->native->buf[0] = av_buffer_create(
        f->native->data[3], 0, [](void *owner, uint8_t *) { CFRelease(owner); }, pixel, 0);
    CHECK(f->native->buf[0]);
    CHECK_EQ(CVPixelBufferLockBaseAddress(pixel, 0), kCVReturnSuccess);
    for (int p = 0; p < 2; ++p)
      fill(static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel, p)),
           int(CVPixelBufferGetBytesPerRowOfPlane(pixel, p)), p, true, bottom, first, last);
    CHECK_EQ(CVPixelBufferUnlockBaseAddress(pixel, 0), kCVReturnSuccess);
  } else {
    v.pixel_format = KIRINO_PIXEL_YUV420P;
    f->native->format = AV_PIX_FMT_YUV420P;
    v.planes = f->planes.data();
    v.plane_count = 3;
    for (int p = 0; p < 3; ++p) {
      int stride = width + n + p;
      auto &buf = f->native->buf[p];
      buf = av_buffer_allocz(size_t(stride) * height);
      CHECK(buf);
      f->native->data[p] = buf->data;
      f->native->linesize[p] = stride;
      f->planes[p] = {buf->data, buf->size, stride};
      fill(buf->data, stride, p, false, bottom, first, last);
    }
  }
  return f;
}

void verify(CVPixelBufferRef pixel, int id) {
  CHECK_EQ(CVPixelBufferGetPixelFormatType(pixel), kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
  CHECK(!CVBufferHasAttachment(pixel, kCVImageBufferFieldCountKey));
  CHECK(!CVBufferHasAttachment(pixel, kCVImageBufferFieldDetailKey));
  CHECK(CVBufferHasAttachment(pixel, kCVImageBufferPixelAspectRatioKey));
  CHECK_EQ(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
  for (int p = 0; p < 2; ++p) {
    auto *src = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel, p));
    auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, p);
    for (int y = 0; y < (p ? height / 2 : height); ++y)
      for (int x = 0; x < width; ++x)
        CHECK_EQ(src[y * stride + x], sample(id, p ? 1 + x % 2 : 0, p ? x / 2 : x, y));
  }
  CHECK_EQ(CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
}

std::vector<int> film(bool long_first) {
  std::vector<int> fields;
  for (int id = 0; id < 32; ++id)
    fields.insert(fields.end(), 2 + (id % 2 != long_first), id);
  return fields;
}

void restore(bool bottom, bool hardware, bool long_first, size_t offset) {
  auto fields = film(long_first);
  InverseTelecine queue;
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(nullptr, &converter), KIRINO_OK);
  size_t consumed = 0, restored = 0;
  auto end = CMTimeMake(1, 1);
  auto receive = [&] {
    while (queue.ready()) {
      auto picture = queue.front();
      if (picture.last) {
        CHECK(consumed >= 5);
        CHECK_EQ(CMTimeCompare(picture.pts, end), 0);
        CHECK_EQ(CMTimeCompare(picture.duration, CMTimeMake(1001, 24000)), 0);
        end = CMTimeAdd(end, picture.duration);
        CVPixelBufferRef pixel = nullptr;
        CHECK_EQ(
            kirino::apple::copy_film(converter, *picture.first, *picture.last, &pixel, nullptr),
            KIRINO_OK);
        int id = fields[offset + 2 * consumed + picture.inputs - 1];
        queue.pop();
        verify(pixel, id);
        CVPixelBufferRelease(pixel);
        ++restored;
      } else {
        CHECK_EQ(picture.inputs, 1u);
        CHECK_EQ(CMTimeCompare(end, CMTimeMake(picture.first->view.pts.value, 90000)), 0);
        end = CMTimeAdd(end, CMTimeMake(3003, 90000));
        queue.pop();
      }
      consumed += picture.inputs;
    }
  };
  for (int n = 0; n < 33; ++n) {
    size_t i = offset + 2 * n;
    queue.push(input(n, fields[i], fields[i + 1], bottom, hardware), 128 << 20);
    receive();
    CHECK_LE(n + 1 - consumed, 4u);
  }
  queue.finish();
  receive();
  CHECK(queue.empty());
  CHECK_EQ(consumed, 33u);
  CHECK(restored >= 16 && restored % 4 == 0);
  CHECK_EQ(CMTimeCompare(end, CMTimeMake(90000 + 33 * 3003, 90000)), 0);
  kirino_apple_video_converter_destroy(converter);
}

void mixed_cadence() {
  // Ten native interlaced frames interrupt two film runs without any
  // timestamp or format change. Require a new acquisition cycle afterwards.
  auto fields = film(false);
  InverseTelecine queue;
  size_t consumed = 0, pictures = 0;
  auto receive = [&] {
    while (queue.ready()) {
      auto picture = queue.front();
      bool restoring = (consumed >= 5 && consumed < 10) || consumed >= 25;
      CHECK_EQ(picture.last != nullptr, restoring);
      CHECK_EQ(picture.first->view.pts.value, 90000 + 3003 * int64_t(consumed));
      consumed += picture.inputs;
      ++pictures;
      queue.pop();
    }
  };
  for (size_t n = 0; n < 30; ++n) {
    bool video = n >= 10 && n < 20;
    auto first = video ? int(n * 2) : fields[2 * n];
    auto last = video ? first + 1 : fields[2 * n + 1];
    queue.push(input(int(n), first, last, false, false), 128 << 20);
    receive();
  }
  queue.finish();
  receive();
  CHECK_EQ(consumed, 30u);
  CHECK_EQ(pictures, 28u);
}

void faint_motion(bool bottom, bool long_first) {
  // A narrow moving feature gives a mean field difference of 0.2. It can
  // confirm the preceding phase, but cannot establish a phase by itself.
  enum class Case { stable, faint, opposite, discontinuous, overlay };
  const auto fields = film(long_first);
  const auto opposite = film(!long_first);
  for (auto test :
       {Case::stable, Case::faint, Case::opposite, Case::discontinuous, Case::overlay}) {
    InverseTelecine queue;
    size_t restored = 0;
    for (size_t n = 0; n < 10; ++n) {
      const auto &ids = n < 5 && test == Case::opposite ? opposite : fields;
      int first = ids[2 * n], last = ids[2 * n + 1];
      bool faint = n >= 5 || test == Case::faint;
      auto f = input(int(n), faint ? 0 : first, faint ? 0 : last, bottom, false);
      if (faint) {
        for (int y = 0; y < height; ++y) {
          auto line = f->native->data[0] + y * f->native->linesize[0];
          int id = (y % 2 == bottom) ? first : last;
          std::fill_n(line, 2, 128 + 8 * id);
          if (test == Case::overlay && y < 4)
            std::fill_n(line + 4 * n, 4, 224);
        }
      }
      if (test == Case::discontinuous && n >= 5)
        ++f->view.format_id;
      queue.push(std::move(f), 128 << 20);
      while (queue.ready()) {
        restored += queue.front().last != nullptr;
        queue.pop();
      }
    }
    CHECK_EQ(restored, test == Case::stable ? 4u : 0u);
  }
}

void faint_stripes(bool bottom, bool long_first) {
  // The third cycle has a small brightness step between the two inputs
  // that would be woven together. The cadence itself never changes.
  const auto fields = film(long_first);
  InverseTelecine queue;
  size_t consumed = 0;
  for (size_t n = 0; n < 20; ++n) {
    auto f = input(int(n), fields[2 * n], fields[2 * n + 1], bottom, false);
    if (n >= 10 && n < 15) {
      size_t split = long_first ? 11 : 12;
      for (int y = 6; y < 18; ++y)
        std::fill_n(f->native->data[0] + y * f->native->linesize[0] + 16, 8,
                    n <= split ? 120 : 130);
    }
    queue.push(std::move(f), 128 << 20);
    while (queue.ready()) {
      auto picture = queue.front();
      CHECK_EQ(picture.last != nullptr, (consumed >= 5 && consumed < 10) || consumed >= 15);
      consumed += picture.inputs;
      queue.pop();
    }
  }
  CHECK_EQ(consumed, 20u);
}

void boundaries() {
  auto fields = film(false);
  for (int event = 0; event < 10; ++event) {
    InverseTelecine queue;
    size_t count = 0;
    for (size_t i = 0; i < 10; ++i) {
      auto f = input(int(i), fields[2 * i], fields[2 * i + 1], false, false);
      if (i == 7) {
        switch (event) {
        case 0:
          ++f->view.epoch;
          break;
        case 1:
          ++f->view.format_id;
          break;
        case 2:
          ++f->view.pts.value;
          break;
        case 3:
          f->view.pts_estimated = true;
          break;
        case 4:
          f->native->repeat_pict = 1;
          break;
        case 5:
          f->view.field_order = KIRINO_FIELD_PROGRESSIVE;
          break;
        case 6:
          f->view.duration.value = 4504;
          break;
        case 7:
          f->view.field_order = KIRINO_FIELD_BOTTOM_FIRST;
          break;
        case 8:
          f->planes[2].size = 1;
          break;
        case 9:
          break;
        }
      }
      queue.push(std::move(f), event == 9 ? 1024 : 128 << 20);
      if (i == 9 && !queue.ready())
        queue.finish();
      while (queue.ready()) {
        CHECK(!queue.front().last);
        queue.pop();
        ++count;
      }
    }
    CHECK_EQ(count, 10u);
  }
}
} // namespace

int main() {
  @autoreleasepool {
    try {
      for (bool bottom : {false, true})
        for (bool long_first : {false, true})
          for (size_t offset = 0; offset < 10; ++offset)
            for (bool hardware : {false, true})
              restore(bottom, hardware, long_first, offset);
      mixed_cadence();
      for (bool bottom : {false, true})
        for (bool long_first : {false, true}) {
          faint_motion(bottom, long_first);
          faint_stripes(bottom, long_first);
        }
      boundaries();
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
