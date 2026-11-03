// SPDX-License-Identifier: MPL-2.0
#include "../probes/bs4k8k/video_surface_evidence.hpp"
#include "KirinoFrameBridge.h"
#include "KirinoVideoScaler.h"
#include "hevc_fixture.hpp"
#include <thread>

static size_t image_size_calls;
static int (*actual_image_size)(void *, AVBufferRef *, size_t);

static void refuse_before_vt_image(const HEVCFixture &fixture) {
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_path = KIRINO_DECODE_REQUIRE_HARDWARE;
  config.max_frame_bytes = 1;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  image_size_calls = 0;
  actual_image_size = raw->storage_hooks.image_size;
  raw->storage_hooks.image_size = [](void *opaque, AVBufferRef *lease, size_t bytes) {
    ++image_size_calls;
    return actual_image_size(opaque, lease, bytes);
  };
  bool refused = false;
  for (const auto &packet : fixture.packets) {
    auto result = kirino_decoder_send(raw, packet.get());
    if (result == KIRINO_OK) {
      KirinoFrame *frame = nullptr;
      result = kirino_decoder_receive(raw, &frame);
      CHECK(!frame);
    }
    if (result == KIRINO_LIMIT) {
      refused = true;
      break;
    }
    CHECK(result == KIRINO_OK || result == KIRINO_AGAIN);
  }
  CHECK(refused);
  CHECK_EQ(kirino_decoder_failure(raw).reason, KIRINO_DECODE_RESOURCE_LIMIT);
  CHECK(kirino_decoder_failure(raw).input_consumed);
  CHECK_EQ(image_size_calls, 0u);
}

static void converter_workspace_pressure(const HEVCFixture &fixture) {
  auto frames = fixture.frames(nullptr, KIRINO_DECODE_SOFTWARE);
  const auto image = kirino::decode::video_image_bound(fixture.width, fixture.height);
  KirinoVideoLimits limits{image, 4 * image, 4};
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(&limits, &budget), KIRINO_OK);
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(budget, &converter), KIRINO_OK);
  CVPixelBufferRef output = nullptr;
  CHECK_EQ(kirino_apple_video_converter_copy_pixel_buffer(converter, frames.front().get(), &output,
                                                          nullptr),
           KIRINO_AGAIN);
  CHECK(!output);
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
  kirino_apple_video_converter_destroy(converter);
  kirino_video_budget_release(budget);
}

static uint64_t pixels(CVPixelBufferRef pixel) {
  CHECK_EQ(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
  uint64_t value = 0;
  for (size_t plane = 0; plane < 2; ++plane) {
    auto *data = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    for (size_t y = 0; y < 8; ++y)
      for (size_t x = 0; x < 8; ++x)
        value = value * 31 + data[y * stride + x];
  }
  CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
  return value;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 3 && argc != 4)
      return 2;
    HEVCFixture fixture(argv[1]);
    std::unique_ptr<HEVCFixture> replacement;
    if (argc == 4)
      replacement = std::make_unique<HEVCFixture>(argv[3]);
    auto path = std::string(argv[2]) == "hardware" ? KIRINO_DECODE_REQUIRE_HARDWARE
                                                   : KIRINO_DECODE_SOFTWARE;
    if (path == KIRINO_DECODE_REQUIRE_HARDWARE)
      refuse_before_vt_image(fixture);
    else
      converter_workspace_pressure(fixture);
    KirinoVideoBudget *budget = nullptr;
    CHECK_EQ(kirino_video_budget_create(nullptr, &budget), KIRINO_OK);
    std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> scope(
        budget, kirino_video_budget_release);
    DecodeEvidence evidence(fixture.width, fixture.height, fixture.depth, fixture.transfer);
    std::vector<uint64_t> hashes;
    KirinoAppleVideoConverter *converter = nullptr;
    for (unsigned generation = 0; generation < 2; ++generation) {
      const auto &current = generation && replacement ? *replacement : fixture;
      evidence.width = current.width;
      evidence.height = current.height;
      evidence.depth = current.depth;
      evidence.transfer = current.transfer;
      auto frames = current.frames(budget, path);
      if (!converter)
        CHECK_EQ(kirino_apple_video_converter_create(budget, &converter), KIRINO_OK);
      for (const auto &frame : frames) {
        CVPixelBufferRef pixel = nullptr;
        CHECK_EQ(
            kirino_apple_video_converter_copy_pixel_buffer(converter, frame.get(), &pixel, nullptr),
            KIRINO_OK);
        CHECK(pixel);
        CHECK(!CVBufferGetAttachment(pixel, kCVImageBufferCGColorSpaceKey, nullptr));
        if (current.primaries < 0)
          CHECK(!CVBufferGetAttachment(pixel, kCVImageBufferColorPrimariesKey, nullptr));
        if (current.transfer < 0)
          CHECK(!CVBufferGetAttachment(pixel, kCVImageBufferTransferFunctionKey, nullptr));
        CHECK(CFGetAllocator(pixel) != kCFAllocatorSystemDefault);
        if (path == KIRINO_DECODE_REQUIRE_HARDWARE) {
          auto native = reinterpret_cast<CVPixelBufferRef>(frame->native->data[3]);
          CHECK_EQ(IOSurfaceGetID(CVPixelBufferGetIOSurface(native)),
                   IOSurfaceGetID(CVPixelBufferGetIOSurface(pixel)));
        }
        const auto &v = *kirino_frame_view(frame.get());
        @autoreleasepool {
          decoded(&evidence, nullptr, noErr, 0, pixel, CMTimeMake(v.pts.value, v.pts.timescale),
                  CMTimeMake(v.duration.value, v.duration.timescale));
        }
        hashes.push_back(pixels(pixel));
        CVBufferRemoveAllAttachments(pixel);
        CFRelease(pixel);
      }
      if (!replacement || generation) {
        kirino_apple_video_converter_reset(converter);
        kirino_apple_video_converter_destroy(converter);
        converter = nullptr;
      }
      frames.clear();
      KirinoVideoUsage usage{};
      kirino_video_budget_usage(budget, &usage);
      CHECK_EQ(usage.images - usage.cache_images, 3u * (generation + 1));
      if (!converter)
        CHECK_EQ(usage.cache_bytes, 0u);
      for (size_t i = 0; i < evidence.presentation.size(); ++i)
        CHECK_EQ(pixels(CMSampleBufferGetImageBuffer(evidence.presentation[i])), hashes[i]);
    }
    CHECK_EQ(evidence.received, 6u);
    CHECK_EQ(evidence.gpu, 6u);
    CHECK_EQ(evidence.valid, fixture.primaries == 9 && fixture.transfer > 0 ? 6u : 0u);
    auto source = evidence.presentation.front();
    KirinoAppleVideoScaler *scaler = nullptr;
    CHECK_EQ(kirino_apple_video_scaler_create(2160, kirino_video_default_limits().max_image_bytes,
                                              budget, &scaler),
             KIRINO_OK);
    CMSampleBufferRef passthrough = nullptr;
    size_t bytes = 0;
    CHECK_EQ(kirino_apple_video_scaler_copy(scaler, source, &passthrough, &bytes, nullptr),
             KIRINO_OK);
    CHECK_EQ(passthrough, source);
    CFRelease(passthrough);
    kirino_apple_video_scaler_destroy(scaler);
    CMSampleBufferRef copy = nullptr;
    CHECK_EQ(kirino_apple_copy_video_sample(
                 source, nullptr, CVPixelBufferGetDataSize(CMSampleBufferGetImageBuffer(source)),
                 &copy, &bytes),
             KIRINO_OK);
    CHECK(copy && copy != source);
    CHECK_EQ(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(copy),
                           CMSampleBufferGetPresentationTimeStamp(source)),
             0);
    CHECK_EQ(pixels(CMSampleBufferGetImageBuffer(copy)), hashes.front());
    KirinoVideoUsage usage{};
    kirino_video_budget_usage(budget, &usage);
    CHECK_EQ(usage.images, 7u);
    CVBufferRemoveAllAttachments(CMSampleBufferGetImageBuffer(copy));
    CFRelease(copy);
    auto held = std::move(evidence.presentation);
    if (evidence.cache) {
      CFRelease(evidence.cache);
      evidence.cache = nullptr;
    }
    std::vector<std::thread> releasers;
    for (auto sample : held)
      releasers.emplace_back([=] { CFRelease(sample); });
    for (auto &thread : releasers)
      thread.join();
    kirino_video_budget_usage(budget, &usage);
    CHECK_EQ(usage.images, 0u);
    CHECK_EQ(usage.image_bytes, 0u);
    CHECK_EQ(usage.workspace_bytes, 0u);
    CHECK_EQ(usage.cache_bytes, 0u);
    std::cout << "public decoder/converter/P010/sample/GPU/retained replacement/copy/concurrent "
                 "release passed\n";
  }
}
