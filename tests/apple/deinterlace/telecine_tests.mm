// SPDX-License-Identifier: MPL-2.0
#include "api/frame_internal.hpp"
#include "bwdif_input.hpp"
#include "check.hpp"
#include "inverse_telecine.hpp"
#include "pixel_buffer.hpp"
#include "planar.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <string>
#include <vector>

namespace {
using kirino::apple::InverseTelecine;
constexpr int width = 80, height = 48;

uint8_t sample(int id, int plane, int x, int y) {
  return uint8_t(24 + (id * 53 + plane * 29 + x + y / 4) % 192);
}

enum class Patch { none, flat, damaged };
constexpr std::array<uint8_t, 3> background{120, 82, 155};

void fill(uint8_t *data, int stride, int p, bool nv12, bool bottom, int first, int last,
          Patch patch) {
  for (int y = 0; y < (p ? height / 2 : height); ++y) {
    int id = (y % 2 == bottom) ? first : last;
    for (int x = 0; x < (p && !nv12 ? width / 2 : width); ++x) {
      const bool uv = p && nv12;
      int component = uv ? 1 + x % 2 : p;
      int col = uv ? x / 2 : x;
      auto value = sample(id, component, col, y);
      if (patch != Patch::none) {
        int u = p ? 2 * col : col;
        int v = p ? 2 * y : y;
        if (u >= 8 && u < 32 && v < 24)
          value = background[component];
        if (patch == Patch::damaged && u >= 16 && u < 24 && v >= 6 && v < 18)
          value += 14;
      }
      data[y * stride + x] = value;
    }
  }
}

InverseTelecine::Frame input(int n, int first, int last, bool bottom, bool hardware,
                             Patch patch = Patch::none) {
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
           int(CVPixelBufferGetBytesPerRowOfPlane(pixel, p)), p, true, bottom, first, last, patch);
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
      fill(buf->data, stride, p, false, bottom, first, last, patch);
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

// Lay drawings out as film pictures. Repeating an id holds that drawing.
std::vector<int> film(const std::vector<int> &drawings, bool long_first) {
  std::vector<int> fields;
  for (size_t n = 0; n < drawings.size(); ++n)
    fields.insert(fields.end(), 2 + (n % 2 != long_first), drawings[n]);
  return fields;
}

// One character per input: R for restored, or . for normal processing.
template <class Edit>
std::string modes(const std::vector<int> &fields, bool bottom, Edit edit, size_t finish = 0) {
  InverseTelecine queue;
  std::string result;
  auto receive = [&] {
    while (queue.ready()) {
      auto picture = queue.front();
      result.append(picture.inputs, picture.last ? 'R' : '.');
      queue.pop();
    }
  };
  for (size_t n = 0; n < fields.size() / 2; ++n) {
    auto f = input(int(n), fields[2 * n], fields[2 * n + 1], bottom, false);
    edit(n, *f);
    if (finish && n == finish) {
      queue.finish();
      receive();
    }
    queue.push(std::move(f), 128 << 20);
    receive();
  }
  queue.finish();
  receive();
  CHECK_EQ(result.size(), fields.size() / 2);
  return result;
}

std::string modes(const std::vector<int> &fields, bool bottom = false) {
  return modes(fields, bottom, [](size_t, KirinoFrame &) {});
}

void append(std::vector<int> &fields, const std::vector<int> &more) {
  fields.insert(fields.end(), more.begin(), more.end());
}

std::vector<int> video(int inputs) {
  std::vector<int> fields;
  for (int n = 0; n < 2 * inputs; ++n)
    fields.push_back(40 + n);
  return fields;
}

const std::vector<int> moving{0, 1, 2, 3, 4, 5, 6, 7};
const std::string acquired = ".....RRRRR";

void held_drawings(bool bottom, bool hardware, bool long_first) {
  // Animation holds each drawing for two or three film pictures, then stops.
  std::vector<int> drawings = moving;
  for (int id : {8, 8, 9, 9, 9, 10, 10, 10, 11, 11, 12, 12, 13, 13, 13, 13})
    drawings.push_back(id);
  drawings.insert(drawings.end(), 16, 13);
  const auto fields = film(drawings, long_first);
  InverseTelecine queue;
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(nullptr, &converter), KIRINO_OK);
  size_t consumed = 0, restored = 0;
  for (size_t n = 0; n < fields.size() / 2; ++n) {
    queue.push(input(int(n), fields[2 * n], fields[2 * n + 1], bottom, hardware), 128 << 20);
    while (queue.ready()) {
      auto picture = queue.front();
      CHECK_EQ(picture.last != nullptr, consumed >= 5);
      if (picture.last) {
        CHECK_EQ(CMTimeCompare(picture.pts, CMTimeAdd(CMTimeMake(90000 + 5 * 3003, 90000),
                                                      CMTimeMake(1001 * restored, 24000))),
                 0);
        CVPixelBufferRef pixel = nullptr;
        CHECK_EQ(
            kirino::apple::copy_film(converter, *picture.first, *picture.last, &pixel, nullptr),
            KIRINO_OK);
        verify(pixel, drawings[4 + restored]);
        CVPixelBufferRelease(pixel);
        ++restored;
      }
      consumed += picture.inputs;
      queue.pop();
    }
  }
  CHECK_EQ(restored, drawings.size() - 4);
  kirino_apple_video_converter_destroy(converter);
}

void interrupted_cadence(bool bottom, bool long_first) {
  auto fields = [&](const std::vector<int> &between, const std::vector<int> &after) {
    auto all = film(moving, long_first);
    append(all, between);
    append(all, film(after, long_first));
    return all;
  };
  const std::string gap(10, '.');
  // Held drawings cannot establish a phase. They restore a remembered one in
  // the third cycle that agrees with it, provided that something moves.
  const std::vector<int> held{8, 8, 9, 9, 9, 10, 10, 10, 11, 11, 12, 12, 12, 13, 13, 13};
  CHECK_EQ(modes(film(held, long_first), bottom), gap + gap);
  CHECK_EQ(modes(fields(video(10), held), bottom), acquired + gap + gap + "RRRRRRRRRR");
  std::vector<int> still(12, 8);
  still.insert(still.end(), {8, 8, 9, 9, 9, 9, 9, 9});
  CHECK_EQ(modes(fields(video(10), still), bottom), acquired + gap + gap + ".....RRRRRRRRRR");
  // Continuous motion still needs only two cycles, on this or another grid.
  CHECK_EQ(modes(fields(video(10), moving), bottom), acquired + gap + acquired);
  CHECK_EQ(modes(fields(video(11), moving), bottom), acquired + gap + "." + acquired);
  // The remembered phase must not be applied to a grid that an edit moved.
  CHECK_EQ(modes(fields(video(11), held), bottom), acquired + gap + gap + gap + ".");
}

void changed_fields(bool bottom, bool long_first) {
  // One change in a carried cycle must fall between two film pictures. Fine
  // horizontal lines in a drawing look like combing but do not matter.
  for (bool lines : {false, true}) {
    for (int change = 1; change < 10; ++change) {
      auto fields = film(moving, long_first);
      for (int n = 0; n < 10; ++n)
        fields.push_back(n < change ? 8 : 9);
      auto result = modes(fields, bottom, [&](size_t n, KirinoFrame &f) {
        for (int y = 4; lines && n >= 10 && y < 44; ++y)
          std::fill_n(f.native->data[0] + y * f.native->linesize[0] + 32, 8, y % 2 ? 200 : 40);
      });
      const bool between =
          change == 5 || change == (long_first ? 3 : 2) || change == (long_first ? 8 : 7);
      CHECK_EQ(result, acquired + (between ? "RRRRR" : "....."));
    }
  }
  // Thin lines can change in one field only. Soft ones leave nothing to comb.
  auto fields = film(moving, long_first);
  fields.insert(fields.end(), 10, 8);
  for (int contrast : {20, 60}) {
    auto result = modes(fields, bottom, [&](size_t n, KirinoFrame &f) {
      for (int y = 0; n >= (bottom ? 12 : 13) && y < height; y += 2)
        for (int x = 0; x < width; ++x)
          f.native->data[0][y * f.native->linesize[0] + x] += contrast;
    });
    CHECK_EQ(result, acquired + (contrast == 20 ? "RRRRR" : "....."));
  }
}

void progressive_interruption() {
  // An encoder can switch to film pictures with repeat flags for one cycle.
  // Four coded pictures then cover the time of five interlaced inputs.
  auto fields = film(moving, false);
  append(fields, {20, 20, 21, 21, 22, 22, 23, 23});
  append(fields, film({8, 8, 9, 9, 9, 10, 10, 10}, false));
  auto coded = [&](bool shifted) {
    return modes(fields, false, [=](size_t n, KirinoFrame &f) {
      if (n < 10)
        return;
      f.view.format_id = n < 14 ? 3 : 4;
      if (n < 14) {
        constexpr int64_t offset[] = {0, 4505, 7508, 12012};
        f.view.field_order = KIRINO_FIELD_PROGRESSIVE;
        f.native->repeat_pict = n % 2 == 0;
        f.view.pts.value = 90000 + 10 * 3003 + offset[n - 10];
        f.view.duration.value = n % 2 ? 3003 : 4504;
      } else {
        f.view.pts.value += 3003 * (shifted ? 2 : 1);
      }
    });
  };
  CHECK_EQ(coded(false), acquired + "....RRRRRRRRRR");
  CHECK_EQ(coded(true), acquired + "..............");
}

void discontinued_cadence() {
  auto fields = film(moving, false);
  append(fields, film({8, 8, 9, 9, 9, 10, 10, 10, 11, 11, 12, 12, 12, 13, 13, 13}, false));
  const std::string restored(10, 'R'), gap(10, '.');
  CHECK_EQ(modes(fields), acquired + restored + restored);
  // Missing pictures may hide an edit, so the phase has to be confirmed again.
  CHECK_EQ(modes(fields, false,
                 [](size_t n, KirinoFrame &f) {
                   if (n >= 10)
                     f.view.pts.value += 5 * 3003;
                 }),
           acquired + gap + restored);
  CHECK_EQ(modes(fields, false, [](size_t, KirinoFrame &) {}, 10), acquired + gap + restored);
  CHECK_EQ(modes(fields, false,
                 [](size_t n, KirinoFrame &f) {
                   if (n == 10)
                     f.view.pts_estimated = true;
                 }),
           acquired + "....." + gap + "RRRRR");
  // Timestamps from another epoch say nothing about the remembered grid.
  CHECK_EQ(modes(fields, false,
                 [](size_t n, KirinoFrame &f) {
                   if (n >= 10)
                     f.view.epoch = f.view.pts.epoch = f.view.duration.epoch = 6;
                 }),
           acquired + gap + gap);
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

void faint_stripes(bool bottom, bool long_first, bool damage_earlier, bool hardware) {
  // Only the split picture of cycle three would weave a bright patch
  // into a flat background. The repeated fields still match.
  const auto fields = film(long_first);
  InverseTelecine queue;
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(nullptr, &converter), KIRINO_OK);
  size_t consumed = 0, restored = 0;
  const size_t split = long_first ? 11 : 12;
  for (size_t n = 0; n < 20; ++n) {
    auto patch = Patch::none;
    if (n >= 10 && n < 15)
      patch = (n <= split) == damage_earlier ? Patch::damaged : Patch::flat;
    queue.push(input(int(n), fields[2 * n], fields[2 * n + 1], bottom, hardware, patch), 128 << 20);
    while (queue.ready()) {
      auto picture = queue.front();
      CHECK_EQ(picture.last != nullptr, consumed >= 5);
      if (picture.last) {
        CHECK_EQ(CMTimeCompare(picture.pts, CMTimeAdd(CMTimeMake(90000 + 5 * 3003, 90000),
                                                      CMTimeMake(1001 * restored, 24000))),
                 0);
        ++restored;
      }
      if (consumed == split) {
        CHECK_EQ(picture.inputs, 2u);
        CVPixelBufferRef pixel = nullptr;
        CHECK_EQ(
            kirino::apple::copy_film(converter, *picture.first, *picture.last, &pixel, nullptr),
            KIRINO_OK);
        CHECK_EQ(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly),
                 kCVReturnSuccess);
        for (int plane = 0; plane < 2; ++plane) {
          auto data =
              static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
          auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
          for (int y = 8 >> plane; y < (16 >> plane); ++y)
            for (int x = 16; x < 24; ++x)
              CHECK_EQ(data[y * stride + x], background[plane ? 1 + x % 2 : 0]);
        }
        CHECK_EQ(CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly),
                 kCVReturnSuccess);
        CVPixelBufferRelease(pixel);
      }
      consumed += picture.inputs;
      queue.pop();
    }
  }
  CHECK_EQ(consumed, 20u);
  CHECK_EQ(restored, 12u);
  kirino_apple_video_converter_destroy(converter);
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

// Restored pictures alternate with pictures that need no conversion pool or
// that use the BWDIF planar window. Neither may release the other's storage.
void converter_reuse() {
  KirinoVideoLimits limits{1024 * 1024, 16 * 1024 * 1024, 16};
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&limits, &budget), KIRINO_OK);
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(budget, &converter), KIRINO_OK);
  auto usage = [&] {
    KirinoVideoUsage used{};
    kirino_video_budget_usage(budget, &used);
    return used;
  };
  auto restore = [&](bool hardware) {
    auto first = input(0, 1, 1, false, hardware), last = input(1, 1, 1, false, hardware);
    CVPixelBufferRef pixel = nullptr;
    CHECK_EQ(kirino::apple::copy_film(converter, *first, *last, &pixel, nullptr), KIRINO_OK);
    CVPixelBufferRelease(pixel);
  };
  auto wrap = [&] {
    auto frame = input(2, 2, 2, false, true);
    CVPixelBufferRef pixel = nullptr;
    CHECK_EQ(
        kirino_apple_video_converter_copy_pixel_buffer(converter, frame.get(), &pixel, nullptr),
        KIRINO_OK);
    CVPixelBufferRelease(pixel);
  };
  auto planar = [&](int n) {
    auto frame = input(n, n, n, false, false);
    CVPixelBufferRef pixel = nullptr;
    CHECK_EQ(kirino::apple::copy_bwdif_input(converter, frame.get(), &pixel, nullptr), KIRINO_OK);
    return pixel;
  };

  restore(true);
  const auto pool = usage();
  CHECK(pool.cache_bytes > 0);
  wrap();
  CHECK_EQ(usage().cache_bytes, pool.cache_bytes);
  CHECK_EQ(usage().workspace_bytes, pool.workspace_bytes);
  // Software output never uses the hardware pool.
  restore(false);
  wrap();
  CHECK_EQ(usage().cache_bytes, 0u);
  CHECK_EQ(usage().workspace_bytes, 0u);

  auto held = planar(3);
  __weak id<MTLBuffer> storage = kd::planar_buffer(held);
  CHECK(storage);
  CVPixelBufferRelease(held);
  restore(false);
  const auto both = usage();
  auto next = planar(4);
  CHECK(kd::planar_buffer(next) == storage);
  CVPixelBufferRelease(next);
  restore(false);
  CHECK_EQ(usage().cache_bytes, both.cache_bytes);
  CHECK_EQ(usage().workspace_bytes, both.workspace_bytes);

  kirino_apple_video_converter_destroy(converter);
  CHECK_EQ(usage().cache_bytes, 0u);
  kirino_video_budget_release(budget);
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
      progressive_interruption();
      discontinued_cadence();
      for (bool bottom : {false, true})
        for (bool long_first : {false, true}) {
          for (bool hardware : {false, true})
            held_drawings(bottom, hardware, long_first);
          interrupted_cadence(bottom, long_first);
          changed_fields(bottom, long_first);
          faint_motion(bottom, long_first);
          for (bool damage_earlier : {false, true})
            for (bool hardware : {false, true})
              faint_stripes(bottom, long_first, damage_earlier, hardware);
        }
      boundaries();
      converter_reuse();
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
