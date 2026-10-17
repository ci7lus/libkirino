// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "frame_factory.hpp"
#include <iostream>

int main() {
  @autoreleasepool {
    try {
      KDProcessor *processor = nullptr;
      CHECK_EQ(kd_create(nullptr, &processor), KD_OK);
      std::unique_ptr<KDProcessor, decltype(&kd_destroy)> owned(processor, kd_destroy);
      auto input = make_frame(64, 48, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
      auto status = kd_send(processor, &input);
      CFRelease(input.buffer);
      CHECK_EQ(status, KD_OK);
      CHECK_EQ(kd_drain(processor), KD_OK);
      auto outputs = drain_outputs(processor);
      CHECK_GT(outputs.size(), 0);
      owned.reset();
      for (auto &output : outputs) {
        auto *view = kd_output_view(output.get());
        CHECK(view->buffer);
        CHECK_EQ(CVPixelBufferGetWidth(view->buffer), 64);
        CHECK_EQ(view->order, KD_PROGRESSIVE);
        CHECK_EQ(CVPixelBufferLockBaseAddress(view->buffer, kCVPixelBufferLock_ReadOnly),
                 kCVReturnSuccess);
        auto *luma =
            static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(view->buffer, 0));
        auto stride = CVPixelBufferGetBytesPerRowOfPlane(view->buffer, 0);
        CHECK(luma);
        CHECK_EQ(luma[8 * stride + 8], 32);
        auto *chroma =
            static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(view->buffer, 1));
        CHECK_EQ(chroma[0], 128);
        CVPixelBufferUnlockBaseAddress(view->buffer, kCVPixelBufferLock_ReadOnly);
      }
      std::cout << "PASS backend 1\n";
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
