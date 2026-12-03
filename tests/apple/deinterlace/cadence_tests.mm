// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "frame_factory.hpp"
#include <functional>
#include <iostream>

struct Inputs {
  std::vector<KDFrame> frames;

  ~Inputs() {
    for (auto &f : frames)
      CFRelease(f.buffer);
  }
};

static const KDConfig per_field{0, 0, {KD_ALGORITHM_YADIF, KD_OUTPUT_PER_FIELD}};
static const KDConfig per_frame{0, 0, {KD_ALGORITHM_YADIF, KD_OUTPUT_PER_FRAME}};

static size_t outputs_per_input(KDFieldOrder order, const KDConfig *config) {
  bool frame = config && config->method.rate == KD_OUTPUT_PER_FRAME;
  return order == KD_PROGRESSIVE || frame ? 1 : 2;
}

static void cadence(const std::vector<KDFieldOrder> &orders, bool nonuniform = false,
                    const KDConfig *config = nullptr) {
  Inputs input;
  CMTime end = CMTimeMake(0, 30000);
  for (size_t i = 0; i < orders.size(); ++i) {
    auto duration = CMTimeMake(nonuniform ? 1001 + int64_t(i) * 157 : 1001, 30000);
    input.frames.push_back(make_frame(64, 48, end, duration, orders[i]));
    end = CMTimeAdd(end, duration);
  }
  auto output = collect(input.frames, config);
  size_t count = 0;
  for (auto order : orders)
    count += outputs_per_input(order, config);
  CHECK_EQ(output.size(), count);
  size_t n = 0;
  for (auto &f : input.frames) {
    auto fields = outputs_per_input(f.order, config);
    auto duration = fields == 1 ? f.duration : CMTimeMultiplyByRatio(f.duration, 1, 2);
    auto pts = f.pts;
    for (size_t i = 0; i < fields; ++i) {
      const auto *v = kd_output_view(output[n++].get());
      CHECK_EQ(CMTimeCompare(v->pts, pts), 0);
      CHECK_EQ(CMTimeCompare(v->duration, duration), 0);
      CHECK_EQ(v->order, KD_PROGRESSIVE);
      pts = CMTimeAdd(pts, duration);
    }
  }
  auto *last = kd_output_view(output.back().get());
  CHECK_EQ(CMTimeCompare(CMTimeAdd(last->pts, last->duration), end), 0);
}

static void field_order(const KDConfig *config = nullptr) {
  for (int scenario = 0; scenario < 3; ++scenario) {
    Inputs input;
    for (int64_t n = 0; n < 3; ++n) {
      auto order = scenario == 0   ? KD_TOP_FIRST
                   : scenario == 1 ? KD_BOTTOM_FIRST
                                   : (n % 2 ? KD_BOTTOM_FIRST : KD_TOP_FIRST);
      auto f = make_frame(64, 48, CMTimeMake(n * 1001, 30000), CMTimeMake(1001, 30000), order);
      CHECK_EQ(CVPixelBufferLockBaseAddress(f.buffer, 0), kCVReturnSuccess);
      auto *p = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(f.buffer, 0));
      auto stride = CVPixelBufferGetBytesPerRowOfPlane(f.buffer, 0);
      for (int y = 0; y < 48; ++y)
        std::fill(p + y * stride, p + y * stride + 64, uint8_t(y % 2 ? 200 : 40));
      CVPixelBufferUnlockBaseAddress(f.buffer, 0);
      input.frames.push_back(f);
    }
    auto outputs = collect(input.frames, config);
    auto per_input = outputs_per_input(KD_TOP_FIRST, config);
    CHECK_EQ(outputs.size(), 3 * per_input);
    for (size_t n = 0; n < outputs.size(); ++n) {
      auto *v = kd_output_view(outputs[n].get());
      CHECK_EQ(CVPixelBufferLockBaseAddress(v->buffer, kCVPixelBufferLock_ReadOnly),
               kCVReturnSuccess);
      auto *p = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(v->buffer, 0));
      auto stride = CVPixelBufferGetBytesPerRowOfPlane(v->buffer, 0);
      auto order = input.frames[n / per_input].order;
      int parity = (n % per_input) ^ (order == KD_BOTTOM_FIRST);
      auto observed = p[(10 + parity) * stride + 16];
      if (observed != (parity ? 200 : 40))
        throw std::runtime_error(
            "field_order order=" + std::to_string(order) + " output=" + std::to_string(n) +
            " row=" + std::to_string(10 + parity) + " observed=" + std::to_string(observed) +
            " expected=" + std::to_string(parity ? 200 : 40));
      CVPixelBufferUnlockBaseAddress(v->buffer, kCVPixelBufferLock_ReadOnly);
    }
  }
}

static void retained_pixels_stay_unchanged() {
  Inputs input;
  KDProcessor *p = nullptr;
  CHECK_EQ(kd_create(nullptr, &p), KD_OK);
  std::unique_ptr<KDProcessor, decltype(&kd_destroy)> owned(p, kd_destroy);
  for (int64_t n = 0; n < 3; ++n) {
    auto f = make_frame(64, 48, CMTimeMake(n * 1001, 30000), CMTimeMake(1001, 30000), KD_TOP_FIRST);
    CHECK_EQ(CVPixelBufferLockBaseAddress(f.buffer, 0), kCVReturnSuccess);
    auto *base = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(f.buffer, 0));
    auto stride = CVPixelBufferGetBytesPerRowOfPlane(f.buffer, 0);
    for (int y = 0; y < 48; ++y)
      std::fill(base + y * stride, base + y * stride + 64, uint8_t(y % 2 ? 200 : 40));
    CVPixelBufferUnlockBaseAddress(f.buffer, 0);
    input.frames.push_back(f);
    CHECK_EQ(kd_send(p, &f), KD_OK);
  }
  CHECK_EQ(kd_drain(p), KD_OK);
  KDOutput *raw = nullptr;
  CHECK_EQ(kd_receive(p, &raw), KD_OK);
  OwnedOutput first(raw, kd_output_release);
  auto pixel = [](CVPixelBufferRef b) {
    CHECK_EQ(CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly), kCVReturnSuccess);
    auto value = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(
        b, 0))[10 * CVPixelBufferGetBytesPerRowOfPlane(b, 0) + 16];
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    return value;
  };
  auto *v = kd_output_view(first.get());
  auto buffer = CVPixelBufferRetain(v->buffer);
  first.reset();
  auto before = pixel(buffer);
  CHECK_EQ(before, 40);
  auto rest = drain_outputs(p);
  owned.reset();
  auto after = pixel(buffer);
  CVPixelBufferRelease(buffer);
  if (before != after)
    throw std::runtime_error("retained pixel before=" + std::to_string(before) +
                             " after=" + std::to_string(after));
}

int main() {
  @autoreleasepool {
    int failed = 0;
    for (auto &[name, f] : std::vector<std::pair<const char *, std::function<void()>>>{
             {"interlaced_3", [] { cadence({KD_TOP_FIRST, KD_TOP_FIRST, KD_TOP_FIRST}); }},
             {"progressive_3", [] { cadence({KD_PROGRESSIVE, KD_PROGRESSIVE, KD_PROGRESSIVE}); }},
             {"single_frame_eof", [] { cadence({KD_TOP_FIRST}); }},
             {"nonuniform_mixed",
              [] { cadence({KD_TOP_FIRST, KD_PROGRESSIVE, KD_BOTTOM_FIRST}, true); }},
             {"field_order", [] { field_order(); }},
             {"interlaced_3_per_field",
              [] { cadence({KD_TOP_FIRST, KD_TOP_FIRST, KD_TOP_FIRST}, false, &per_field); }},
             {"interlaced_3_per_frame",
              [] { cadence({KD_TOP_FIRST, KD_TOP_FIRST, KD_TOP_FIRST}, false, &per_frame); }},
             {"progressive_3_per_frame",
              [] { cadence({KD_PROGRESSIVE, KD_PROGRESSIVE, KD_PROGRESSIVE}, false, &per_frame); }},
             {"single_frame_eof_per_frame", [] { cadence({KD_TOP_FIRST}, false, &per_frame); }},
             {"nonuniform_mixed_per_frame",
              [] { cadence({KD_TOP_FIRST, KD_PROGRESSIVE, KD_BOTTOM_FIRST}, true, &per_frame); }},
             {"field_order_per_frame", [] { field_order(&per_frame); }},
             {"retained_pixels", retained_pixels_stay_unchanged}}) {
      try {
        f();
        std::cout << "PASS " << name << '\n';
      } catch (const std::exception &e) {
        ++failed;
        std::cerr << "FAIL " << name << ": " << e.what() << '\n';
      }
    }
    return failed ? 1 : 0;
  }
}
