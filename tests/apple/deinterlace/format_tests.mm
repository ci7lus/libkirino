// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "frame_factory.hpp"
#include <functional>
#include <iostream>
using Processor = std::unique_ptr<KDProcessor, decltype(&kd_destroy)>;

static Processor create(const KDConfig &config) {
  KDProcessor *p = nullptr;
  CHECK_EQ(kd_create(&config, &p), KD_OK);
  return {p, kd_destroy};
}

static void metadata(const KDConfig &config, bool unknown = false) {
  auto f = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  if (unknown)
    CVBufferRemoveAllAttachments(f.buffer);
  else {
    int h = 4, v = 3;
    auto horizontal = CFNumberCreate(nullptr, kCFNumberIntType, &h),
         vertical = CFNumberCreate(nullptr, kCFNumberIntType, &v);
    const void *keys[] = {kCVImageBufferPixelAspectRatioHorizontalSpacingKey,
                          kCVImageBufferPixelAspectRatioVerticalSpacingKey};
    const void *values[] = {horizontal, vertical};
    auto sar = CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                  &kCFTypeDictionaryValueCallBacks);
    CVBufferSetAttachment(f.buffer, kCVImageBufferPixelAspectRatioKey, sar,
                          kCVAttachmentMode_ShouldPropagate);
    CFRelease(sar);
    CFRelease(horizontal);
    CFRelease(vertical);
    const void *aperture_keys[] = {kCVImageBufferCleanApertureWidthKey,
                                   kCVImageBufferCleanApertureHeightKey,
                                   kCVImageBufferCleanApertureHorizontalOffsetKey,
                                   kCVImageBufferCleanApertureVerticalOffsetKey};
    int values_int[] = {60, 44, 0, 0};
    CFNumberRef aperture_values[4];
    for (int i = 0; i < 4; ++i)
      aperture_values[i] = CFNumberCreate(nullptr, kCFNumberIntType, &values_int[i]);
    auto aperture =
        CFDictionaryCreate(nullptr, aperture_keys, (const void **)aperture_values, 4,
                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVBufferSetAttachment(f.buffer, kCVImageBufferCleanApertureKey, aperture,
                          kCVAttachmentMode_ShouldPropagate);
    CFRelease(aperture);
    for (auto value : aperture_values)
      CFRelease(value);
    CVBufferSetAttachment(f.buffer, kCVImageBufferChromaLocationTopFieldKey,
                          kCVImageBufferChromaLocation_Left, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(f.buffer, kCVImageBufferChromaLocationBottomFieldKey,
                          kCVImageBufferChromaLocation_Left, kCVAttachmentMode_ShouldPropagate);
  }
  auto outputs = collect({f}, &config);
  CHECK_EQ(outputs.size(), 2);
  for (auto &o : outputs)
    CHECK(same_color_and_geometry(f.buffer, kd_output_view(o.get())->buffer));
  CFRelease(f.buffer);
}

static void format_change_reset(const KDConfig &config) {
  auto p = create(config);
  auto a = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  auto b = make_frame(80, 60, CMTimeMake(1001, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  CHECK_EQ(kd_send(p.get(), &a), KD_OK);
  CHECK_EQ(kd_send(p.get(), &b), KD_UNSUPPORTED);
  kd_reset(p.get(), 1);
  b.epoch = 1;
  CHECK_EQ(kd_send(p.get(), &a), KD_INVALID);
  CHECK_EQ(kd_send(p.get(), &b), KD_OK);
  CFRelease(a.buffer);
  CFRelease(b.buffer);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto outputs = drain_outputs(p.get());
  CHECK_EQ(outputs.size(), 2);
  for (auto &o : outputs) {
    CHECK_EQ(kd_output_view(o.get())->epoch, 1);
    CHECK_EQ(CVPixelBufferGetWidth(kd_output_view(o.get())->buffer), 80);
  }
}

static void metadata_change_requires_reset(const KDConfig &config) {
  auto p = create(config);
  auto a = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  auto b = make_frame(64, 48, CMTimeMake(1001, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  CVBufferSetAttachment(b.buffer, kCVImageBufferYCbCrMatrixKey,
                        kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
  CHECK_EQ(kd_send(p.get(), &a), KD_OK);
  CHECK_EQ(kd_send(p.get(), &b), KD_UNSUPPORTED);
  CFRelease(a.buffer);
  CFRelease(b.buffer);
}

static void unknown_duration(const KDConfig &config) {
  auto p = create(config);
  auto a = make_frame(64, 48, CMTimeMake(0, 30000), kCMTimeInvalid, KD_TOP_FIRST);
  CHECK_EQ(kd_send(p.get(), &a), KD_INVALID);
  CFRelease(a.buffer);
}

static void progressive_does_not_mutate_input(const KDConfig &config) {
  auto f = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_PROGRESSIVE);
  int one = 1;
  auto count = CFNumberCreate(nullptr, kCFNumberIntType, &one);
  CVBufferSetAttachment(f.buffer, kCVImageBufferFieldCountKey, count,
                        kCVAttachmentMode_ShouldPropagate);
  CFRelease(count);
  auto outputs = collect({f}, &config);
  CHECK_EQ(outputs.size(), 1);
  auto after = CVBufferCopyAttachment(f.buffer, kCVImageBufferFieldCountKey, nullptr);
  CHECK(after);
  if (after)
    CFRelease(after);
  CFRelease(f.buffer);
}

static void full_range(const KDConfig &config) {
  auto f = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST,
                      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
  auto outputs = collect({f}, &config);
  CHECK_EQ(outputs.size(), 2);
  for (auto &o : outputs) {
    auto b = kd_output_view(o.get())->buffer;
    CHECK_EQ(CVPixelBufferGetPixelFormatType(b), kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    CHECK(same_color_and_geometry(f.buffer, b));
  }
  auto p = create(config);
  auto video = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  CHECK_EQ(kd_send(p.get(), &video), KD_OK);
  CHECK_EQ(kd_send(p.get(), &f), KD_UNSUPPORTED);
  CFRelease(video.buffer);
  CFRelease(f.buffer);
}

static void reject_hdr(const KDConfig &config) {
  for (auto transfer : {kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
                        kCVImageBufferTransferFunction_ITU_R_2100_HLG}) {
    auto p = create(config);
    auto f = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
    CVBufferSetAttachment(f.buffer, kCVImageBufferTransferFunctionKey, transfer,
                          kCVAttachmentMode_ShouldPropagate);
    auto status = kd_send(p.get(), &f);
    CFRelease(f.buffer);
    CHECK_EQ(status, KD_UNSUPPORTED);
  }
}

static void reject_non_surface(const KDConfig &config) {
  std::vector<uint8_t> bytes(64 * 48 * 3 / 2, 128);
  void *planes[] = {bytes.data(), bytes.data() + 64 * 48};
  size_t widths[] = {64, 32}, heights[] = {48, 24}, strides[] = {64, 64};
  CVPixelBufferRef buffer = nullptr;
  CHECK_EQ(CVPixelBufferCreateWithPlanarBytes(nullptr, 64, 48,
                                              kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                              bytes.data(), bytes.size(), 2, planes, widths,
                                              heights, strides, nullptr, nullptr, nullptr, &buffer),
           kCVReturnSuccess);
  CHECK(!CVPixelBufferGetIOSurface(buffer));
  auto p = create(config);
  KDFrame f{buffer, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), 0, KD_TOP_FIRST};
  auto status = kd_send(p.get(), &f);
  CFRelease(buffer);
  CHECK_EQ(status, KD_UNSUPPORTED);
}

int main() {
  @autoreleasepool {
    int failed = 0;
    using Test = std::pair<const char *, std::function<void(const KDConfig &)>>;
    for (auto &[name, f] :
         std::vector<Test>{{"metadata", [](const KDConfig &c) { metadata(c); }},
                           {"unknown_metadata", [](const KDConfig &c) { metadata(c, true); }},
                           {"format_change_reset", format_change_reset},
                           {"metadata_change_requires_reset", metadata_change_requires_reset},
                           {"unknown_duration", unknown_duration},
                           {"progressive_input_immutable", progressive_does_not_mutate_input},
                           {"full_range", full_range},
                           {"reject_hdr", reject_hdr},
                           {"non_surface", reject_non_surface}}) {
      for (auto algorithm : {KD_ALGORITHM_YADIF, KD_ALGORITHM_BWDIF}) {
        auto label = algorithm == KD_ALGORITHM_BWDIF ? "BWDIF" : "YADIF";
        try {
          f({0, 0, {algorithm, KD_OUTPUT_PER_FIELD}});
          std::cout << "PASS " << label << " " << name << '\n';
        } catch (const std::exception &e) {
          ++failed;
          std::cerr << "FAIL " << label << " " << name << ": " << e.what() << '\n';
        }
      }
    }
    return failed ? 1 : 0;
  }
}
