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

  explicit Input(const KDFrame &input) : frame(input) { CVPixelBufferRetain(frame.buffer); }

  ~Input() { CVPixelBufferRelease(frame.buffer); }
};

struct Interval {
  std::shared_ptr<Input> input;
  CMTime pts, duration;
};
} // namespace

struct KDProcessor {
  std::unique_ptr<kd::Backend> backend = kd::make_backend();
  std::list<Interval> intervals;
  KDConfig limits;
  bool draining = false, failed = false, epoch_set = false;
  uint64_t epoch = 0;

  explicit KDProcessor(const KDConfig *config) : limits(config ? *config : KDConfig{}) {
    if (!limits.max_pending_frames)
      limits.max_pending_frames = 32;
    if (!limits.max_pending_bytes)
      limits.max_pending_bytes = 128 * 1024 * 1024;
  }
};

namespace {
template <class F> KDStatus boundary(KDProcessor *processor, F &&operation) noexcept {
  @autoreleasepool {
    try {
      return operation();
    } catch (...) {
      if (processor) {
        processor->failed = true;
        processor->intervals.clear();
        processor->backend.reset();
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
    if (p->failed)
      return KD_FAILED;
    if (p->draining)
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
    if (p->intervals.size() + outputs > p->limits.max_pending_frames ||
        bytes > p->limits.max_pending_bytes / (p->intervals.size() + outputs))
      return KD_LIMIT;
    auto retained = std::make_shared<Input>(*input);
    std::list<Interval> pending;
    auto half = input->order == KD_PROGRESSIVE ? input->duration
                                               : CMTimeMultiplyByRatio(input->duration, 1, 2);
    pending.push_back({retained, input->pts, half});
    if (outputs == 2)
      pending.push_back(
          {retained, CMTimeAdd(input->pts, half), CMTimeSubtract(input->duration, half)});
    auto status = p->backend->send(*input);
    if (status != KD_OK)
      return status;
    p->intervals.splice(p->intervals.end(), pending);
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
    if (p->failed)
      return KD_FAILED;
    auto owned = std::make_unique<KDOutput>();
    auto status = p->backend->receive(&owned->frame.buffer);
    if (status == KD_END && !p->intervals.empty()) {
      p->failed = true;
      return KD_FAILED;
    }
    if (status != KD_OK)
      return status;
    if (p->intervals.empty()) {
      p->failed = true;
      return KD_FAILED;
    }
    auto interval = p->intervals.front();
    p->intervals.pop_front();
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
    if (p->failed)
      return KD_FAILED;
    auto status = p->backend->drain();
    if (status == KD_OK)
      p->draining = true;
    return status;
  });
}

extern "C" void kd_reset(KDProcessor *p, uint64_t epoch) {
  if (!p)
    return;
  boundary(p, [&] {
    p->backend.reset();
    p->intervals.clear();
    p->backend = kd::make_backend();
    p->draining = false;
    p->failed = false;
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
