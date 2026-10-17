// SPDX-License-Identifier: MPL-2.0
#import <Foundation/Foundation.h>
#include <iostream>
#include <kirino_deinterlace.h>
#include <memory>
#include <stdexcept>

static void require(bool condition) {
  if (!condition)
    throw std::runtime_error("synthetic frame processing failed");
}

static CVPixelBufferRef input() {
  auto attributes = @{
    (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    (id)kCVPixelBufferMetalCompatibilityKey : @YES
  };
  CVPixelBufferRef buffer = nullptr;
  require(CVPixelBufferCreate(nullptr, 64, 48, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                              (CFDictionaryRef)attributes, &buffer) == kCVReturnSuccess);
  require(CVPixelBufferLockBaseAddress(buffer, 0) == kCVReturnSuccess);
  for (size_t plane = 0; plane < 2; ++plane) {
    auto *bytes = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(buffer, plane); ++y)
      std::fill(bytes + y * stride, bytes + y * stride + 64, plane ? 128 : 96);
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  return buffer;
}

int main() {
  @autoreleasepool {
    try {
      KDProcessor *raw = nullptr;
      require(kd_create(nullptr, &raw) == KD_OK);
      std::unique_ptr<KDProcessor, decltype(&kd_destroy)> processor(raw, kd_destroy);
      for (int n = 0; n < 3; ++n) {
        KDFrame f{input(), CMTimeMake(n * 1001, 30000), CMTimeMake(1001, 30000), 0, KD_TOP_FIRST};
        auto s = kd_send(raw, &f);
        CVPixelBufferRelease(f.buffer);
        require(s == KD_OK);
      }
      require(kd_drain(raw) == KD_OK);
      size_t count = 0;
      CMTime end = kCMTimeInvalid;
      std::unique_ptr<KDOutput, decltype(&kd_output_release)> first(nullptr, kd_output_release);
      for (;;) {
        KDOutput *out = nullptr;
        auto s = kd_receive(raw, &out);
        if (s == KD_END)
          break;
        require(s == KD_OK);
        const auto *v = kd_output_view(out);
        require(v && v->order == KD_PROGRESSIVE);
        end = CMTimeAdd(v->pts, v->duration);
        ++count;
        if (!first)
          first.reset(out);
        else
          kd_output_release(out);
      }
      processor.reset();
      require(count == 6 && CMTimeCompare(end, CMTimeMake(3003, 30000)) == 0);
      require(CVPixelBufferGetWidth(kd_output_view(first.get())->buffer) == 64);
      std::cout << "processed_frames=" << count << '\n';
      return 0;
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
