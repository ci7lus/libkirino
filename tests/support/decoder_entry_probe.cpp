// SPDX-License-Identifier: MPL-2.0
#include "decoder_entry_probe.h"
#include <atomic>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

namespace {
std::atomic<uint64_t> opens{0}, sends{0}, receives{0};
thread_local VideoAllocationFaultCounts allocation_faults{};

void *fault_video_allocation(size_t bytes) {
  if (allocation_faults.pending) {
    allocation_faults.pending = 0;
    ++allocation_faults.hits;
    return nullptr;
  }
  return av_malloc(bytes);
}

int trace_open(AVCodecContext *c, const AVCodec *codec, AVDictionary **options) {
  ++opens;
  return avcodec_open2(c, codec, options);
}

int trace_send(AVCodecContext *c, const AVPacket *p) {
  ++sends;
  return avcodec_send_packet(c, p);
}

int trace_receive(AVCodecContext *c, AVFrame *f) {
  ++receives;
  return avcodec_receive_frame(c, f);
}

#define INTERPOSE(replacement, original)                                                           \
  __attribute__((used, section("__DATA,__interpose"))) static const struct {                       \
    const void *to;                                                                                \
    const void *from;                                                                              \
  } interpose_##replacement = {reinterpret_cast<const void *>(&replacement),                       \
                               reinterpret_cast<const void *>(&original)}
INTERPOSE(trace_open, avcodec_open2);
INTERPOSE(trace_send, avcodec_send_packet);
INTERPOSE(trace_receive, avcodec_receive_frame);
INTERPOSE(fault_video_allocation, av_malloc);
#undef INTERPOSE
} // namespace

extern "C" DecoderEntryCounts kirino_test_decoder_entries() {
  return {opens.load(), sends.load(), receives.load()};
}

extern "C" void kirino_test_fail_next_video_allocation() {
  ++allocation_faults.arms;
  allocation_faults.pending = 1;
}

extern "C" VideoAllocationFaultCounts kirino_test_video_allocation_faults() {
  return allocation_faults;
}
