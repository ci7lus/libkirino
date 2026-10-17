// SPDX-License-Identifier: MPL-2.0
#include "backend_internal.hpp"
#include <atomic>
#include <climits>
#include <list>
#include <memory>

struct KDOutput {
  std::atomic<unsigned> references{1};
  KDFrame frame{};

  ~KDOutput() {
    if (frame.buffer)
      CVPixelBufferRelease(frame.buffer);
  }
};

namespace {
struct Input {
  KDFrame frame;
  size_t bytes;

  explicit Input(const KDFrame &input, size_t charge) : frame(input), bytes(charge) {
    CVPixelBufferRetain(frame.buffer);
  }

  ~Input() { CVPixelBufferRelease(frame.buffer); }
};

struct Interval {
  std::shared_ptr<Input> input;
  CMTime pts, duration;
};
} // namespace

struct KDProcessor {
  enum class Phase { Accepting, Draining, Failed };
  std::unique_ptr<kd::Backend> backend = kd::make_backend();
  std::list<Interval> intervals;
  KDConfig limits;
  Phase phase = Phase::Accepting;
  bool epoch_set = false;
  size_t pending_bytes = 0;
  uint64_t epoch = 0;

  explicit KDProcessor(const KDConfig *config) : limits(config ? *config : KDConfig{}) {
    if (!limits.max_pending_frames)
      limits.max_pending_frames = 32;
    if (!limits.max_pending_bytes)
      limits.max_pending_bytes = 128 * 1024 * 1024;
  }

  void fail() noexcept {
    phase = Phase::Failed;
    intervals.clear();
    pending_bytes = 0;
    backend.reset();
  }
};

namespace {
template <class F> KDStatus boundary(KDProcessor *processor, F &&operation) noexcept {
  @autoreleasepool {
    try {
      return operation();
    } catch (...) {
      if (processor) {
        processor->fail();
      }
      return KD_FAILED;
    }
  }
}

bool numeric(CMTime time) { return CMTIME_IS_NUMERIC(time) && time.timescale > 0; }
} // namespace

extern "C" KDStatus kd_create(const KDConfig *config, KDProcessor **output) {
  if (!output)
    return KD_INVALID;
  *output = nullptr;
  return boundary(nullptr, [&] {
    *output = new KDProcessor(config);
    return KD_OK;
  });
}

extern "C" KDStatus kd_send(KDProcessor *p, const KDFrame *input) {
  if (!p || !input || !input->buffer)
    return KD_INVALID;
  return boundary(p, [&] {
    if (p->phase == KDProcessor::Phase::Failed)
      return KD_FAILED;
    if (p->phase == KDProcessor::Phase::Draining)
      return KD_INVALID;
    if (input->order == KD_UNKNOWN)
      return KD_UNSUPPORTED;
    if (input->order != KD_PROGRESSIVE && input->order != KD_TOP_FIRST &&
        input->order != KD_BOTTOM_FIRST)
      return KD_INVALID;
    auto transfer =
        CVBufferCopyAttachment(input->buffer, kCVImageBufferTransferFunctionKey, nullptr);
    bool hdr = transfer && (CFEqual(transfer, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) ||
                            CFEqual(transfer, kCVImageBufferTransferFunction_ITU_R_2100_HLG));
    if (transfer)
      CFRelease(transfer);
    if (hdr)
      return KD_UNSUPPORTED;
    if (!numeric(input->pts) || !numeric(input->duration) ||
        CMTimeCompare(input->duration, kCMTimeZero) <= 0)
      return KD_INVALID;
    if (p->epoch_set && input->epoch != p->epoch)
      return KD_INVALID;
    auto width = CVPixelBufferGetWidth(input->buffer),
         height = CVPixelBufferGetHeight(input->buffer);
    auto format = CVPixelBufferGetPixelFormatType(input->buffer);
    if (!width || !height || width > INT_MAX || height > INT_MAX || width % 2 || height % 2)
      return KD_UNSUPPORTED;
    if (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
        format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
      return KD_UNSUPPORTED;
    size_t outputs = input->order == KD_PROGRESSIVE ? 1 : 2;
    size_t bytes = CVPixelBufferGetDataSize(input->buffer);
    if (!bytes)
      return KD_UNSUPPORTED;
    if (outputs > p->limits.max_pending_frames ||
        p->intervals.size() > p->limits.max_pending_frames - outputs ||
        bytes > p->limits.max_pending_bytes ||
        p->pending_bytes > p->limits.max_pending_bytes - bytes)
      return KD_LIMIT;
    auto retained = std::make_shared<Input>(*input, bytes);
    std::list<Interval> pending;
    auto half = input->order == KD_PROGRESSIVE ? input->duration
                                               : CMTimeMultiplyByRatio(input->duration, 1, 2);
    pending.push_back({retained, input->pts, half});
    if (outputs == 2)
      pending.push_back(
          {retained, CMTimeAdd(input->pts, half), CMTimeSubtract(input->duration, half)});
    auto status = p->backend->send(*input);
    if (status == KD_FAILED)
      p->fail();
    if (status != KD_OK)
      return status;
    p->intervals.splice(p->intervals.end(), pending);
    p->pending_bytes += bytes;
    p->epoch = input->epoch;
    p->epoch_set = true;
    return KD_OK;
  });
}

extern "C" KDStatus kd_receive(KDProcessor *p, KDOutput **output) {
  if (output)
    *output = nullptr;
  if (!p || !output)
    return KD_INVALID;
  return boundary(p, [&] {
    if (p->phase == KDProcessor::Phase::Failed)
      return KD_FAILED;
    auto owned = std::make_unique<KDOutput>();
    auto status = p->backend->receive(&owned->frame.buffer);
    if (status == KD_END && !p->intervals.empty()) {
      p->fail();
      return KD_FAILED;
    }
    if (status == KD_FAILED)
      p->fail();
    if (status != KD_OK)
      return status;
    if (p->intervals.empty()) {
      p->fail();
      return KD_FAILED;
    }
    auto interval = p->intervals.front();
    p->intervals.pop_front();
    if (interval.input.use_count() == 1)
      p->pending_bytes -= interval.input->bytes;
    CVBufferPropagateAttachments(interval.input->frame.buffer, owned->frame.buffer);
    CVBufferRemoveAttachment(owned->frame.buffer, kCVImageBufferFieldCountKey);
    CVBufferRemoveAttachment(owned->frame.buffer, kCVImageBufferFieldDetailKey);
    owned->frame.pts = interval.pts;
    owned->frame.duration = interval.duration;
    owned->frame.epoch = interval.input->frame.epoch;
    owned->frame.order = KD_PROGRESSIVE;
    *output = owned.release();
    return KD_OK;
  });
}

extern "C" KDStatus kd_drain(KDProcessor *p) {
  if (!p)
    return KD_INVALID;
  return boundary(p, [&] {
    if (p->phase == KDProcessor::Phase::Failed)
      return KD_FAILED;
    p->phase = KDProcessor::Phase::Draining;
    auto status = p->backend->drain();
    if (status == KD_FAILED)
      p->fail();
    return status;
  });
}

extern "C" void kd_reset(KDProcessor *p, uint64_t epoch) {
  if (!p)
    return;
  boundary(p, [&] {
    p->backend.reset();
    p->intervals.clear();
    p->pending_bytes = 0;
    p->backend = kd::make_backend();
    p->phase = KDProcessor::Phase::Accepting;
    p->epoch = epoch;
    p->epoch_set = true;
    return KD_OK;
  });
}

extern "C" void kd_destroy(KDProcessor *p) {
  @autoreleasepool {
    delete p;
  }
}

extern "C" const KDFrame *kd_output_view(const KDOutput *output) {
  return output ? &output->frame : nullptr;
}

extern "C" void kd_output_retain(KDOutput *output) {
  if (output)
    output->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kd_output_release(KDOutput *output) {
  if (output && output->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete output;
}
