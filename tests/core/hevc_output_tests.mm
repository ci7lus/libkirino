// SPDX-License-Identifier: MPL-2.0
#include "../probes/bs4k8k/video_surface_evidence.hpp"
#include "KirinoFrameBridge.h"
#include "KirinoVideoScaler.h"
#include "decoder_entry_probe.h"
#include "hevc_fixture.hpp"
#include <thread>
extern "C" {
#include <libavutil/ambient_viewing_environment.h>
#include <libavutil/mastering_display_metadata.h>
}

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

static bool vt_selected, vt_failure_injected, vt_fail_malloc;
static AVPixelFormat (*actual_format)(AVCodecContext *, const AVPixelFormat *);
static int (*actual_storage_reserve)(void *, const AVVideoStorageRequest *, AVBufferRef **);

static void vt_creation_failure_detail(const HEVCFixture &fixture, bool malloc_failure) {
  KirinoVideoBudget *budget = nullptr;
  CHECK_EQ(kirino_video_budget_create(nullptr, &budget), KIRINO_OK);
  std::unique_ptr<KirinoVideoBudget, decltype(&kirino_video_budget_release)> images(
      budget, kirino_video_budget_release);
  KirinoDecodeConfig config{};
  config.epoch = 7;
  config.video_path = KIRINO_DECODE_REQUIRE_HARDWARE;
  config.video_budget = budget;
  KirinoDecoder *raw = nullptr;
  CHECK_EQ(kirino_decoder_create(&fixture.track, &config, &raw, nullptr), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  vt_selected = vt_failure_injected = false;
  vt_fail_malloc = malloc_failure;
  actual_format = raw->context->get_format;
  actual_storage_reserve = raw->storage_hooks.reserve;
  raw->context->get_format = [](AVCodecContext *context, const AVPixelFormat *formats) {
    auto selected = actual_format(context, formats);
    if (selected == AV_PIX_FMT_VIDEOTOOLBOX)
      vt_selected = true;
    return selected;
  };
  raw->storage_hooks.reserve = [](void *opaque, const AVVideoStorageRequest *request,
                                  AVBufferRef **out) {
    if (vt_selected && !vt_failure_injected && request->kind == AV_VIDEO_STORAGE_WORKSPACE) {
      vt_failure_injected = true;
      if (!vt_fail_malloc) {
        *out = nullptr;
        return static_cast<KirinoDecoder *>(opaque)->resource_failure(AVERROR(ENOBUFS));
      }
      auto result = actual_storage_reserve(opaque, request, out);
      CHECK_EQ(result, 0);
      CHECK(*out);
      kirino_test_fail_next_video_allocation();
      return result;
    }
    return actual_storage_reserve(opaque, request, out);
  };
  KirinoStatus result = KIRINO_OK;
  for (const auto &packet : fixture.packets) {
    result = kirino_decoder_send(raw, packet.get());
    if (result != KIRINO_OK && result != KIRINO_AGAIN)
      break;
    KirinoFrame *frame = nullptr;
    result = kirino_decoder_receive(raw, &frame);
    kirino_frame_release(frame);
    if (result != KIRINO_OK && result != KIRINO_AGAIN)
      break;
  }
  auto failure = kirino_decoder_failure(raw);
  auto faults = kirino_test_video_allocation_faults();
  std::cerr << "VT creation fault malloc=" << malloc_failure << " status=" << result
            << " reason=" << failure.reason << " native=" << failure.native_code
            << " consumed=" << failure.input_consumed << " armed=" << faults.arms
            << " hits=" << faults.hits << '\n';
  CHECK(vt_failure_injected);
  CHECK_EQ(faults.arms, malloc_failure ? 1u : 0u);
  CHECK_EQ(faults.hits, malloc_failure ? 1u : 0u);
  CHECK_EQ(faults.pending, 0u);
  CHECK_EQ(result, malloc_failure ? KIRINO_NO_MEMORY : KIRINO_LIMIT);
  CHECK_EQ(failure.reason,
           malloc_failure ? KIRINO_DECODE_ALLOCATION_FAILED : KIRINO_DECODE_RESOURCE_LIMIT);
  CHECK_EQ(failure.native_code, malloc_failure ? AVERROR(ENOMEM) : AVERROR(ENOBUFS));
  CHECK(failure.input_consumed);
  decoder.reset();
  KirinoVideoUsage usage{};
  kirino_video_budget_usage(budget, &usage);
  CHECK_EQ(usage.images, 0u);
  CHECK_EQ(usage.workspace_bytes, 0u);
  CHECK_EQ(usage.image_bytes, 0u);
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

static void hdr_payloads_survive_software_conversion(const HEVCFixture &fixture) {
  auto frames = fixture.frames(nullptr, KIRINO_DECODE_SOFTWARE);
  CHECK_EQ(fixture.transfer, 18);
  const uint8_t master_a[] = {0, 30, 0, 40, 0, 50, 0, 60,  0, 10, 0, 20,
                              0, 70, 0, 80, 0, 0,  3, 232, 0, 0,  0, 9};
  const uint8_t master_b[] = {0, 31, 0, 41, 0, 51, 0, 61,  0, 11, 0, 21,
                              0, 71, 0, 81, 0, 0,  3, 233, 0, 0,  0, 10};
  const uint8_t light_a[] = {3, 232, 0, 200}, light_b[] = {3, 233, 0, 201};
  const uint8_t ambient_a[] = {0, 0, 1, 244, 0, 90, 0, 100},
                ambient_b[] = {0, 0, 1, 245, 0, 91, 0, 101};
  KirinoAppleVideoConverter *converter = nullptr;
  CHECK_EQ(kirino_apple_video_converter_create(nullptr, &converter), KIRINO_OK);
  std::vector<CMSampleBufferRef> held;
  auto check = [&](CFTypeRef value, const uint8_t *data, size_t size) {
    CHECK(value && CFGetTypeID(value) == CFDataGetTypeID());
    auto bytes = static_cast<CFDataRef>(value);
    CHECK_EQ(CFDataGetLength(bytes), static_cast<CFIndex>(size));
    CHECK_EQ(memcmp(CFDataGetBytePtr(bytes), data, size), 0);
  };
  for (unsigned n = 0; n < 3; ++n) {
    auto *native = frames[n]->native;
    av_frame_remove_side_data(native, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    av_frame_remove_side_data(native, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    av_frame_remove_side_data(native, AV_FRAME_DATA_AMBIENT_VIEWING_ENVIRONMENT);
    if (n < 2) {
      auto *master = av_mastering_display_metadata_create_side_data(native);
      CHECK(master);
      for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 2; ++j)
          master->display_primaries[i][j] = {10 + 20 * i + 10 * j + int(n), 50000};
      master->white_point[0] = {70 + int(n), 50000};
      master->white_point[1] = {80 + int(n), 50000};
      master->max_luminance = {1000 + int(n), 10000};
      master->min_luminance = {9 + int(n), 10000};
      master->has_primaries = master->has_luminance = 1;
      auto *light = av_content_light_metadata_create_side_data(native);
      CHECK(light);
      light->MaxCLL = 1000 + n;
      light->MaxFALL = 200 + n;
      auto *ambient = av_ambient_viewing_environment_create_side_data(native);
      CHECK(ambient);
      ambient->ambient_illuminance = {500 + int(n), 10000};
      ambient->ambient_light_x = {90 + int(n), 50000};
      ambient->ambient_light_y = {100 + int(n), 50000};
    }
    CVPixelBufferRef pixel = nullptr;
    CHECK_EQ(
        kirino_apple_video_converter_copy_pixel_buffer(converter, frames[n].get(), &pixel, nullptr),
        KIRINO_OK);
    CMVideoFormatDescriptionRef description = nullptr;
    CHECK_EQ(CMVideoFormatDescriptionCreateForImageBuffer(nullptr, pixel, &description), noErr);
    CMSampleTimingInfo timing{CMTimeMake(1001, 60000), CMTimeMake(n * 1001, 60000), kCMTimeInvalid};
    CMSampleBufferRef sample = nullptr;
    CHECK_EQ(
        CMSampleBufferCreateReadyWithImageBuffer(nullptr, pixel, description, &timing, &sample),
        noErr);
    for (auto key :
         {kCVImageBufferMasteringDisplayColorVolumeKey, kCVImageBufferContentLightLevelInfoKey,
          kCVImageBufferAmbientViewingEnvironmentKey}) {
      auto value = CVBufferCopyAttachment(pixel, key, nullptr);
      if (n == 2)
        CHECK(!value);
      else if (key == kCVImageBufferMasteringDisplayColorVolumeKey)
        check(value, n ? master_b : master_a, sizeof(master_a));
      else if (key == kCVImageBufferContentLightLevelInfoKey)
        check(value, n ? light_b : light_a, sizeof(light_a));
      else
        check(value, n ? ambient_b : ambient_a, sizeof(ambient_a));
      if (value) {
        CHECK(CFEqual(value, CMFormatDescriptionGetExtension(description, key)));
        CFRelease(value);
      }
    }
    CFRelease(description);
    CFRelease(pixel);
    held.push_back(sample);
  }
  frames.back()->native->color_trc = AVCOL_TRC_SMPTE2084;
  frames.back()->view.colour_transfer = 16;
  CVPixelBufferRef pq = nullptr;
  CHECK_EQ(
      kirino_apple_video_converter_copy_pixel_buffer(converter, frames.back().get(), &pq, nullptr),
      KIRINO_OK);
  CHECK(pq);
  auto transfer = CVBufferCopyAttachment(pq, kCVImageBufferTransferFunctionKey, nullptr);
  CHECK(transfer && CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ));
  CFRelease(transfer);
  CFRelease(pq);
  frames.clear();
  kirino_apple_video_converter_destroy(converter);
  for (unsigned n = 0; n < 3; ++n) {
    auto image = CMSampleBufferGetImageBuffer(held[n]);
    const uint8_t stale[] = {1};
    CFDataRef data = CFDataCreate(nullptr, stale, sizeof(stale));
    for (auto key :
         {kCVImageBufferMasteringDisplayColorVolumeKey, kCVImageBufferContentLightLevelInfoKey,
          kCVImageBufferAmbientViewingEnvironmentKey})
      CVBufferSetAttachment(image, key, data, kCVAttachmentMode_ShouldPropagate);
    CFRelease(data);
    CMSampleBufferRef copy = nullptr;
    size_t bytes = 0;
    CHECK_EQ(kirino_apple_copy_video_sample(held[n], nullptr, CVPixelBufferGetDataSize(image),
                                            &copy, &bytes),
             KIRINO_OK);
    auto description = CMSampleBufferGetFormatDescription(copy);
    for (auto key : {kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
                     kCMFormatDescriptionExtension_ContentLightLevelInfo,
                     kCMFormatDescriptionExtension_AmbientViewingEnvironment}) {
      auto value = CMFormatDescriptionGetExtension(description, key);
      if (n == 2)
        CHECK(!value);
      else if (key == kCMFormatDescriptionExtension_MasteringDisplayColorVolume)
        check(value, n ? master_b : master_a, sizeof(master_a));
      else if (key == kCMFormatDescriptionExtension_ContentLightLevelInfo)
        check(value, n ? light_b : light_a, sizeof(light_a));
      else
        check(value, n ? ambient_b : ambient_a, sizeof(ambient_a));
    }
    CHECK(CFEqual(CMFormatDescriptionGetExtension(description,
                                                  kCMFormatDescriptionExtension_TransferFunction),
                  kCVImageBufferTransferFunction_ITU_R_2100_HLG));
    CFRelease(copy);
    CFRelease(held[n]);
  }
  std::cout << "native HDR side data/changed/absent/immutable sample/copy after producer "
               "destruction passed\n";
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 3 && argc != 4)
      return 2;
    HEVCFixture fixture(argv[1]);
    if (std::string(argv[2]) == "vt-refusal" || std::string(argv[2]) == "vt-malloc") {
      vt_creation_failure_detail(fixture, std::string(argv[2]) == "vt-malloc");
      return 0;
    }
    if (std::string(argv[2]) == "hdr") {
      hdr_payloads_survive_software_conversion(fixture);
      return 0;
    }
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
    CHECK_EQ(kirino_apple_video_scaler_create(std::min(fixture.height, 2160),
                                              kirino_video_default_limits().max_image_bytes, budget,
                                              &scaler),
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
