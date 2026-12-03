// SPDX-License-Identifier: MPL-2.0
#include "backend_internal.hpp"
#include "check.hpp"
#include "frame_factory.hpp"
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>

namespace {
enum class Fault { None, Create, Send, Receive, Drain, DrainAgain, EarlyEnd };

struct State {
  ~State();
  Fault fault = Fault::None;
  int resources = 0, backends = 0;
};

State *active = nullptr;

State::~State() {
  if (active == this)
    active = nullptr;
}

class Fake final : public kd::Backend {
  State &state;
  const KDOutputRate rate;
  std::deque<CVPixelBufferRef> pending;
  bool draining = false;

public:
  Fake(State &s, KDOutputRate r) : state(s), rate(r) { ++state.backends; }

  ~Fake() override {
    for (auto b : pending)
      CVPixelBufferRelease(b);
    --state.backends;
  }

  unsigned outputs(KDFieldOrder order) const noexcept override {
    return order == KD_PROGRESSIVE || rate == KD_OUTPUT_PER_FRAME ? 1 : 2;
  }

  KDStatus send(const KDFrame &f) override {
    if (state.fault == Fault::Send) {
      state.fault = Fault::None;
      return KD_FAILED;
    }
    for (unsigned n = 0; n < outputs(f.order); ++n)
      pending.push_back(CVPixelBufferRetain(f.buffer));
    return KD_OK;
  }

  KDStatus receive(CVPixelBufferRef *out) override {
    *out = nullptr;
    if (state.fault == Fault::Receive) {
      state.fault = Fault::None;
      return KD_FAILED;
    }
    if (state.fault == Fault::EarlyEnd) {
      state.fault = Fault::None;
      return KD_END;
    }
    if (pending.empty())
      return draining ? KD_END : KD_AGAIN;
    *out = pending.front();
    pending.pop_front();
    return KD_OK;
  }

  KDStatus drain() override {
    if (state.fault == Fault::Drain) {
      state.fault = Fault::None;
      return KD_FAILED;
    }
    if (state.fault == Fault::DrainAgain) {
      state.fault = Fault::None;
      return KD_AGAIN;
    }
    draining = true;
    return KD_OK;
  }
};

KDFrame input(State &s, size_t stride = 64) {
  size_t size = stride * 48 * 3 / 2;
  auto *data = static_cast<uint8_t *>(std::calloc(1, size));
  CHECK(data);
  ++s.resources;
  void *planes[] = {data, data + stride * 48};
  size_t widths[] = {64, 32}, heights[] = {48, 24}, strides[] = {stride, stride};
  CVPixelBufferRef b = nullptr;
  auto status = CVPixelBufferCreateWithPlanarBytes(
      nullptr, 64, 48, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, data, size, 2, planes,
      widths, heights, strides,
      [](void *context, const void *data, size_t, size_t, const void *[]) {
        std::free(const_cast<void *>(data));
        --static_cast<State *>(context)->resources;
      },
      &s, nullptr, &b);
  CHECK_EQ(status, kCVReturnSuccess);
  return {b, CMTimeMake(0, 30000), CMTimeMake(1001, 30000), 0, KD_TOP_FIRST};
}

using Processor = std::unique_ptr<KDProcessor, decltype(&kd_destroy)>;

Processor create(State &s, const KDConfig *config = nullptr) {
  active = &s;
  KDProcessor *p = nullptr;
  CHECK_EQ(kd_create(config, &p), KD_OK);
  return {p, kd_destroy};
}

void capacity() {
  State state;
  auto f = input(state), next = input(state);
  KDConfig config{2, CVPixelBufferGetDataSize(f.buffer), {}};
  auto p = create(state, &config);
  CHECK_EQ(kd_send(p.get(), &f), KD_OK);
  auto refs = CFGetRetainCount(next.buffer);
  CHECK_EQ(kd_send(p.get(), &next), KD_LIMIT);
  CHECK_EQ(CFGetRetainCount(next.buffer), refs);
  CFRelease(f.buffer);
  KDOutput *a = nullptr, *b = nullptr;
  CHECK_EQ(kd_receive(p.get(), &a), KD_OK);
  CHECK_EQ(kd_receive(p.get(), &b), KD_OK);
  CHECK_EQ(kd_send(p.get(), &next), KD_OK);
  CFRelease(next.buffer);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto rest = drain_outputs(p.get());
  p.reset();
  CHECK_EQ(state.backends, 0);
  CHECK_GT(state.resources, 0);
  kd_output_release(a);
  kd_output_release(b);
  rest.clear();
  CHECK_EQ(state.resources, 0);
}

void variable_stride_byte_limit() {
  State state;
  std::vector<KDFrame> frames;
  for (auto stride : {512, 256, 128, 128, 64})
    frames.push_back(input(state, stride));
  size_t cap = 0;
  for (int n = 0; n < 4; ++n)
    cap += CVPixelBufferGetDataSize(frames[n].buffer);
  KDConfig config{32, cap, {}};
  auto p = create(state, &config);
  for (int n = 0; n < 4; ++n)
    CHECK_EQ(kd_send(p.get(), &frames[n]), KD_OK);
  auto refs = CFGetRetainCount(frames[4].buffer);
  CHECK_EQ(kd_send(p.get(), &frames[4]), KD_LIMIT);
  CHECK_EQ(CFGetRetainCount(frames[4].buffer), refs);
  for (auto &f : frames)
    CFRelease(f.buffer);
  p.reset();
  CHECK_EQ(state.resources, 0);
}

void failure(Fault fault) {
  State state;
  auto p = create(state);
  auto f = input(state);
  CHECK_EQ(kd_send(p.get(), &f), KD_OK);
  state.fault = fault;
  KDOutput *out = nullptr;
  auto status = fault == Fault::Send    ? kd_send(p.get(), &f)
                : fault == Fault::Drain ? kd_drain(p.get())
                                        : kd_receive(p.get(), &out);
  CHECK_EQ(status, KD_FAILED);
  CHECK(!out);
  CFRelease(f.buffer);
  CHECK_EQ(kd_receive(p.get(), &out), KD_FAILED);
  CHECK(!out);
  CHECK_EQ(state.resources, 0);
  CHECK_EQ(state.backends, 0);
  kd_reset(p.get(), 4);
  auto fresh = input(state);
  fresh.epoch = 4;
  CHECK_EQ(kd_send(p.get(), &fresh), KD_OK);
  CFRelease(fresh.buffer);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto output = drain_outputs(p.get());
  for (auto &o : output)
    CHECK_EQ(kd_output_view(o.get())->epoch, 4);
  p.reset();
  output.clear();
  CHECK_EQ(state.resources, 0);
  CHECK_EQ(state.backends, 0);
}

void reset_and_create_failure() {
  State state;
  auto p = create(state);
  auto f = input(state);
  CHECK_EQ(kd_send(p.get(), &f), KD_OK);
  CFRelease(f.buffer);
  kd_reset(p.get(), 2);
  CHECK_EQ(state.resources, 0);
  KDOutput *o = nullptr;
  CHECK_EQ(kd_receive(p.get(), &o), KD_AGAIN);
  CHECK(!o);
  state.fault = Fault::Create;
  kd_reset(p.get(), 3);
  CHECK_EQ(kd_receive(p.get(), &o), KD_FAILED);
  CHECK_EQ(state.backends, 0);
  p.reset();
  KDProcessor *bad = nullptr;
  CHECK_EQ(kd_create(nullptr, &bad), KD_FAILED);
  CHECK(!bad);
  CHECK_EQ(state.resources, 0);
}

void drain_retry_blocks_send() {
  State state;
  auto p = create(state);
  auto f = input(state);
  CHECK_EQ(kd_send(p.get(), &f), KD_OK);
  state.fault = Fault::DrainAgain;
  CHECK_EQ(kd_drain(p.get()), KD_AGAIN);
  CHECK_EQ(kd_send(p.get(), &f), KD_INVALID);
  CFRelease(f.buffer);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto out = drain_outputs(p.get());
  p.reset();
  out.clear();
  CHECK_EQ(state.resources, 0);
}

void per_frame_reserves_one_slot() {
  for (auto rate : {KD_OUTPUT_PER_FIELD, KD_OUTPUT_PER_FRAME}) {
    State state;
    auto f = input(state);
    KDConfig config{1, CVPixelBufferGetDataSize(f.buffer), {KD_ALGORITHM_YADIF, rate}};
    auto p = create(state, &config);
    CHECK_EQ(kd_send(p.get(), &f), rate == KD_OUTPUT_PER_FRAME ? KD_OK : KD_LIMIT);
    CFRelease(f.buffer);
    p.reset();
    CHECK_EQ(state.resources, 0);
  }
}

void reset_keeps_method() {
  State state;
  KDConfig config{0, 0, {KD_ALGORITHM_YADIF, KD_OUTPUT_PER_FRAME}};
  auto p = create(state, &config);
  kd_reset(p.get(), 0);
  auto f = input(state);
  CHECK_EQ(kd_send(p.get(), &f), KD_OK);
  CHECK_EQ(kd_drain(p.get()), KD_OK);
  auto output = drain_outputs(p.get());
  CHECK_EQ(output.size(), 1);
  const auto *v = kd_output_view(output[0].get());
  CHECK_EQ(CMTimeCompare(v->pts, f.pts), 0);
  CHECK_EQ(CMTimeCompare(v->duration, f.duration), 0);
  CFRelease(f.buffer);
  p.reset();
  output.clear();
  CHECK_EQ(state.resources, 0);
}

void unknown_method() {
  State state;
  active = &state;
  KDConfig algorithm{}, rate{};
  algorithm.method.algorithm = static_cast<KDAlgorithm>(9);
  rate.method.rate = static_cast<KDOutputRate>(7);
  for (auto *config : {&algorithm, &rate}) {
    auto *p = reinterpret_cast<KDProcessor *>(&state);
    CHECK_EQ(kd_create(config, &p), KD_INVALID);
    CHECK(!p);
    CHECK_EQ(state.backends, 0);
  }
}
} // namespace

namespace kd {
std::unique_ptr<Backend> make_backend(const KDMethod &method) {
  CHECK(active);
  if (active->fault == Fault::Create)
    throw std::runtime_error("synthetic create failure");
  return std::make_unique<Fake>(*active, method.rate);
}
} // namespace kd

int main() {
  @autoreleasepool {
    int failed = 0;
    for (auto &[name, f] : std::vector<std::pair<const char *, std::function<void()>>>{
             {"capacity", capacity},
             {"variable_stride_bytes", variable_stride_byte_limit},
             {"send_failure", [] { failure(Fault::Send); }},
             {"receive_failure", [] { failure(Fault::Receive); }},
             {"drain_failure", [] { failure(Fault::Drain); }},
             {"early_end", [] { failure(Fault::EarlyEnd); }},
             {"reset_create", reset_and_create_failure},
             {"drain_retry", drain_retry_blocks_send},
             {"per_frame_slots", per_frame_reserves_one_slot},
             {"reset_keeps_method", reset_keeps_method},
             {"unknown_method", unknown_method}}) {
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
