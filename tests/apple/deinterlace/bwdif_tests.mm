// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "frame_factory.hpp"
#include <algorithm>
#include <array>
#include <iostream>

namespace {
using Processor = std::unique_ptr<KDProcessor, decltype(&kd_destroy)>;

Processor create() {
  KDConfig config{4, 0, {KD_ALGORITHM_BWDIF, KD_OUTPUT_PER_FIELD}};
  KDProcessor *processor = nullptr;
  CHECK_EQ(kd_create(&config, &processor), KD_OK);
  return {processor, kd_destroy};
}

// Both planes contain two adjacent signals. At the middle picture, the change
// between fields is 8 for even bytes and 96 for odd bytes. The two retained
// lines differ by 96. This exercises both sides of the interpolation threshold.
KDFrame pattern(int64_t index) {
  auto input =
      make_frame(66, 50, CMTimeMake(index * 1001, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
  auto buffer = input.buffer;
  CHECK_EQ(CVPixelBufferLockBaseAddress(buffer, 0), kCVReturnSuccess);
  for (int plane = 0; plane < 2; ++plane) {
    auto base = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    auto row = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(buffer, plane); ++y)
      std::fill_n(base + row * y, 66, 128);
    auto center = base + row * (plane ? 9 : 17);
    for (int x = 0; x < 66; ++x) {
      int delta = x % 2 ? 48 : 4;
      if (index < 2)
        center[x] = static_cast<uint8_t>(128 + (index ? delta : -delta));
      (center - row)[x] = index == 1 ? 80 : 0;
      (center + row)[x] = index == 1 ? 176 : 0;
      if (index == 1)
        (center - 3 * row)[x] = (center + 3 * row)[x] = 0;
    }
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  return input;
}

void check_line(CVPixelBufferRef buffer, uint8_t even, uint8_t odd) {
  CHECK_EQ(CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
  for (int plane = 0; plane < 2; ++plane) {
    auto base = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    auto row = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    auto center = base + row * (plane ? 9 : 17);
    for (int x = 0; x < 66; ++x)
      CHECK_EQ(center[x], x % 2 ? odd : even);
  }
  CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
}

OwnedOutput receive(KDProcessor *processor) {
  KDOutput *output = nullptr;
  CHECK_EQ(kd_receive(processor, &output), KD_OK);
  CHECK(output);
  return {output, kd_output_release};
}

void interpolation() {
  auto p = create();
  auto a = pattern(0), b = pattern(1), c = pattern(2);
  CHECK_EQ(kd_send(p.get(), &a), KD_OK);
  KDOutput *empty = nullptr;
  CHECK_EQ(kd_receive(p.get(), &empty), KD_AGAIN);
  CHECK_EQ(kd_send(p.get(), &b), KD_OK);
  // Both output slots must be released before a third input can be accepted.
  CHECK_EQ(kd_send(p.get(), &c), KD_LIMIT);
  auto first = receive(p.get());
  CHECK_EQ(kd_send(p.get(), &c), KD_LIMIT);
  auto second = receive(p.get());
  CHECK_EQ(kd_send(p.get(), &c), KD_OK);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto rest = drain_outputs(p.get());
  CHECK_EQ(rest.size(), 4u);
  p.reset();
  check_line(a.buffer, 124, 80);
  check_line(b.buffer, 132, 176);
  CFRelease(a.buffer);
  CFRelease(b.buffer);
  CFRelease(c.buffer);
  check_line(kd_output_view(first.get())->buffer, 0, 0);
  check_line(kd_output_view(second.get())->buffer, 124, 80);
  check_line(kd_output_view(rest[0].get())->buffer, 134, 158);
  check_line(kd_output_view(rest[1].get())->buffer, 132, 176);
  check_line(kd_output_view(rest[2].get())->buffer, 2, 24);
  check_line(kd_output_view(rest[3].get())->buffer, 128, 128);
}

void reset_discards_second_field() {
  auto p = create();
  auto a = pattern(0), b = pattern(1);
  CHECK_EQ(kd_send(p.get(), &a), KD_OK);
  CHECK_EQ(kd_send(p.get(), &b), KD_OK);
  auto retained = receive(p.get());
  kd_reset(p.get(), 2);
  KDOutput *empty = nullptr;
  CHECK_EQ(kd_receive(p.get(), &empty), KD_AGAIN);
  b.epoch = 2;
  CHECK_EQ(kd_send(p.get(), &b), KD_OK);
  CFRelease(a.buffer);
  CFRelease(b.buffer);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto fresh = drain_outputs(p.get());
  CHECK_EQ(fresh.size(), 2u);
  for (auto &output : fresh)
    CHECK_EQ(kd_output_view(output.get())->epoch, 2u);
  // The new epoch has only one picture. Its first output must interpolate
  // from the retained lines (80, 176 and two outer zeros) on both planes.
  check_line(kd_output_view(fresh[0].get())->buffer, 158, 158);
  check_line(kd_output_view(fresh[1].get())->buffer, 132, 176);
  check_line(kd_output_view(retained.get())->buffer, 0, 0);
}
} // namespace

int main() {
  @autoreleasepool {
    try {
      interpolation();
      reset_discards_second_field();
      std::cout << "PASS BWDIF interpolation and reset\n";
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
}
