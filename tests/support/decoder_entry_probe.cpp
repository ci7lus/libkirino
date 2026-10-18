// SPDX-License-Identifier: MPL-2.0
#include "decoder_entry_probe.h"
#include <atomic>
extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {
std::atomic<uint64_t> opens{0}, sends{0}, receives{0};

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
#undef INTERPOSE
} // namespace

extern "C" DecoderEntryCounts kirino_test_decoder_entries() {
  return {opens.load(), sends.load(), receives.load()};
}
