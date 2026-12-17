// SPDX-License-Identifier: MPL-2.0
#include "api/frame_internal.hpp"
#include "bwdif_input.hpp"
#include "check.hpp"
#include "frame_factory.hpp"
#include "planar.hpp"
#include "video_backing.hpp"
#include <array>
#include <cstring>
#include <iostream>
#include <type_traits>

namespace {
using Pixel =
    std::unique_ptr<std::remove_pointer_t<CVPixelBufferRef>, decltype(&CVPixelBufferRelease)>;
using Processor = std::unique_ptr<KDProcessor, decltype(&kd_destroy)>;

struct Source {
  KirinoFrame frame;

  // Separate allocations, nonzero offsets and three different strides.
  Source(int seed, KirinoColourRange range = KIRINO_RANGE_LIMITED, int width = 66) {
    frame.native = av_frame_alloc();
    CHECK(frame.native);
    auto &v = frame.view;
    v.kind = KIRINO_MEDIA_VIDEO;
    v.width = frame.native->width = width;
    v.height = frame.native->height = 50;
    v.pixel_format = KIRINO_PIXEL_YUV420P;
    v.bit_depth = 8;
    v.colour_range = range;
    v.colour_matrix = v.colour_transfer = v.colour_primaries = 1;
    v.field_order = KIRINO_FIELD_TOP_FIRST;
    v.sar_num = 4;
    v.sar_den = 3;
    v.chroma_location = KIRINO_CHROMA_LEFT;
    auto *f = frame.native;
    f->format = AV_PIX_FMT_YUV420P;
    for (int p = 0; p < 3; ++p) {
      const int w = p ? width / 2 : width, h = p ? v.height / 2 : v.height;
      f->linesize[p] = w + 9 + p + seed;
      f->buf[p] = av_buffer_allocz(size_t(f->linesize[p]) * h + 128);
      CHECK(f->buf[p]);
      f->data[p] = f->buf[p]->data + 4 + p;
      for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
          f->data[p][y * f->linesize[p] + x] = uint8_t(37 * seed + x * 5 + y * y + p * 81);
    }
  }
};

struct Converter {
  KirinoVideoBudget *budget = nullptr;
  KirinoAppleVideoConverter *handle = nullptr;

  explicit Converter(KirinoVideoLimits limits = {1024 * 1024, 16 * 1024 * 1024, 12}) {
    CHECK_EQ(kirino_video_budget_create(&limits, &budget), KIRINO_OK);
    CHECK_EQ(kirino_apple_video_converter_create(budget, &handle), KIRINO_OK);
  }

  ~Converter() {
    kirino_apple_video_converter_destroy(handle);
    kirino_video_budget_release(budget);
  }

  KirinoVideoUsage usage() const {
    KirinoVideoUsage used{};
    kirino_video_budget_usage(budget, &used);
    return used;
  }

  Pixel copy(const Source &source, bool planar = true) const {
    CVPixelBufferRef pixel = nullptr;
    auto make =
        planar ? kirino::apple::copy_bwdif_input : kirino_apple_video_converter_copy_pixel_buffer;
    CHECK_EQ(make(handle, &source.frame, &pixel, nullptr), KIRINO_OK);
    CHECK(pixel);
    return {pixel, CVPixelBufferRelease};
  }

  void reject(const Source &source, KirinoStatus expected) const {
    CVPixelBufferRef pixel = nullptr;
    KirinoAppleFailureDetail failure{};
    CHECK_EQ(kirino::apple::copy_bwdif_input(handle, &source.frame, &pixel, &failure), expected);
    CHECK(!pixel);
    if (expected == KIRINO_LIMIT)
      CHECK_EQ(failure.limit.budget, KIRINO_APPLE_BUDGET_IMAGE_BOUND);
  }
};

void reuse_and_reset() {
  Converter converter;
  auto first = converter.copy(Source(1));
  const auto bytes = kd::input_bytes(first.get());
  CHECK_EQ(converter.usage().cache_bytes, bytes);
  auto second = converter.copy(Source(2));
  auto third = converter.copy(Source(3));
  __weak id<MTLBuffer> storage = kd::planar_buffer(second.get());
  CHECK(storage != kd::planar_buffer(first.get()));
  CHECK(storage != kd::planar_buffer(third.get()));
  converter.reject(Source(4), KIRINO_AGAIN);
  CHECK_EQ(converter.usage().images, 3u);
  CHECK_EQ(converter.usage().cache_bytes, 3 * bytes);
  second.reset();
  auto next = converter.copy(Source(4));
  CHECK_EQ(kd::planar_buffer(next.get()), storage);
  auto luma = [](const Pixel &p) {
    return *static_cast<const uint8_t *>(kd::planar_buffer(p.get()).contents);
  };
  CHECK_EQ(luma(first), 37);
  CHECK_EQ(luma(next), 148);
  CHECK_EQ(luma(third), 111);
  first.reset();
  third.reset();
  auto resized = converter.copy(Source(5, KIRINO_RANGE_FULL, 128));
  CHECK_EQ(converter.usage().images, 2u);
  CHECK_EQ(luma(next), 148);
  resized.reset();
  kirino_apple_video_converter_reset(converter.handle);
  CHECK_EQ(converter.usage().images, 1u);
  CHECK_EQ(luma(next), 148);
  next.reset();
  CHECK_EQ(converter.usage().images, 0u);
  CHECK_EQ(converter.usage().workspace_bytes, 0u);
  CHECK_EQ(converter.usage().cache_bytes, 0u);
}

void limits() {
  Source source(2);
  Converter small({1024, 1024 * 1024, 3});
  small.reject(source, KIRINO_LIMIT);
  CHECK_EQ(small.usage().workspace_bytes, 0u);
  CHECK_EQ(small.usage().images, 0u);

  // The byte budget can fill up while there are still unused image slots.
  auto bound = kirino::apple::video_image_bound(source.frame.view.width, source.frame.view.height);
  auto total = bound + kirino::apple::video_wrapper_bytes;
  Converter tight({bound, total, 3});
  auto held = tight.copy(source);
  tight.reject(source, KIRINO_AGAIN);
  CHECK_EQ(tight.usage().images, 1u);
  CHECK_EQ(tight.usage().workspace_bytes, kirino::apple::video_wrapper_bytes);
  CHECK_LE(tight.usage().peak_bytes, total);
  held.reset();
  CHECK(tight.copy(source));
  CHECK_EQ(tight.usage().workspace_bytes, 0u);

  Converter single({1024 * 1024, 1024 * 1024, 1});
  auto input = single.copy(source);
  single.reject(source, KIRINO_AGAIN);
  auto bytes = kd::input_bytes(input.get());
  KDFrame frame{input.get(), kCMTimeZero, CMTimeMake(1, 30), 0, KD_TOP_FIRST};
  for (const auto &config :
       std::array<KDConfig, 3>{{{4, bytes - 1, {KD_ALGORITHM_BWDIF, KD_OUTPUT_PER_FIELD}},
                                {4, bytes, {KD_ALGORITHM_BWDIF, KD_OUTPUT_PER_FIELD}},
                                {4, bytes, {KD_ALGORITHM_YADIF, KD_OUTPUT_PER_FIELD}}}}) {
    KDProcessor *raw = nullptr;
    CHECK_EQ(kd_create(&config, &raw), KD_OK);
    Processor kd(raw, kd_destroy);
    if (config.method.algorithm == KD_ALGORITHM_YADIF) {
      CHECK_EQ(kd_send(raw, &frame), KD_UNSUPPORTED);
    } else if (config.max_pending_bytes < bytes) {
      CHECK_EQ(kd_send(raw, &frame), KD_LIMIT);
    } else {
      CHECK_EQ(kd_send(raw, &frame), KD_OK);
      CHECK_EQ(kd_send(raw, &frame), KD_LIMIT);
      kd_reset(raw, 0);
      CHECK_EQ(kd_send(raw, &frame), KD_OK);
    }
  }
  input.reset();
  CHECK(single.copy(source));
  source.frame.native->buf[2]->size = 1;
  single.reject(source, KIRINO_INVALID_DATA);
  CHECK_EQ(single.usage().workspace_bytes, 0u);
}

void compare_pixels(CVPixelBufferRef a, CVPixelBufferRef b) {
  CHECK(same_color_and_geometry(a, b));
  CHECK_EQ(CVPixelBufferGetPixelFormatType(a), CVPixelBufferGetPixelFormatType(b));
  CHECK(!CVBufferHasAttachment(a, kd::planar_key()));
  CHECK(!CVBufferHasAttachment(a, kCVImageBufferFieldCountKey));
  CHECK_EQ(CVPixelBufferGetPlaneCount(a), 2u);
  CHECK(CVPixelBufferGetIOSurface(a));
  CHECK_EQ(CVPixelBufferLockBaseAddress(a, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
  CHECK_EQ(CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
  for (int plane = 0; plane < 2; ++plane) {
    auto row = [plane](CVPixelBufferRef buffer, size_t y) {
      return static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane)) +
             y * CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    };
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(a, plane); ++y)
      CHECK_EQ(std::memcmp(row(a, y), row(b, y), CVPixelBufferGetWidth(a)), 0);
  }
  CVPixelBufferUnlockBaseAddress(a, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
}

void mixed_window(KirinoColourRange range, KDOutputRate rate) {
  KDConfig config{6, 0, {KD_ALGORITHM_BWDIF, rate}};
  std::vector<Pixel> pixels;
  std::vector<KDFrame> planar, nv12;
  {
    Converter packed, reference;
    int i = 0;
    for (auto order : {KD_TOP_FIRST, KD_PROGRESSIVE, KD_BOTTOM_FIRST}) {
      Source source(++i, range);
      for (auto *inputs : {&planar, &nv12}) {
        pixels.push_back((inputs == &planar ? packed : reference).copy(source, inputs == &planar));
        auto pixel = pixels.back().get();
        CHECK_EQ(kd::planar(CVPixelBufferGetPixelFormatType(pixel)), inputs == &planar);
        inputs->push_back({pixel, CMTimeMake(i, 30), CMTimeMake(1, 30), 0, order});
      }
    }
  }
  auto actual = collect(planar, &config), expected = collect(nv12, &config);
  pixels.clear();
  CHECK_EQ(actual.size(), rate == KD_OUTPUT_PER_FIELD ? 5u : 3u);
  CHECK_EQ(actual.size(), expected.size());
  for (size_t n = 0; n < actual.size(); ++n) {
    auto a = kd_output_view(actual[n].get()), b = kd_output_view(expected[n].get());
    CHECK_EQ(CMTimeCompare(a->pts, b->pts), 0);
    CHECK_EQ(CMTimeCompare(a->duration, b->duration), 0);
    compare_pixels(a->buffer, b->buffer);
  }
}
} // namespace

int main() {
  @autoreleasepool {
    try {
      reuse_and_reset();
      limits();
      for (auto range : {KIRINO_RANGE_LIMITED, KIRINO_RANGE_FULL, KIRINO_RANGE_UNKNOWN})
        for (auto rate : {KD_OUTPUT_PER_FRAME, KD_OUTPUT_PER_FIELD})
          mixed_window(range, rate);
      std::cout << "PASS BWDIF planar inputs\n";
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
