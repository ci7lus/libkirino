// SPDX-License-Identifier: MPL-2.0
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
extern "C" {
#include <libavformat/avformat.h>
}

namespace {
struct Admission {
  int calls = 0, reclaims = 0;
  int64_t held = 12 * 1024 * 1024, peak = 0, audio_retained = 0;
  bool late_pressure = false;
  bool reject = false;
  int reject_after = 0;
  AVFormatContext *format = nullptr;
  bool saw_unknown = false, transition_seen = false;
};
#if KIRINO_COMPRESSED_ADMISSION
int admit(void *opaque, AVMediaType kind, int64_t projected) {
  auto &state = *static_cast<Admission *>(opaque);
  ++state.calls;
  for (unsigned i = 0; state.format && i < state.format->nb_streams; ++i) {
    auto *stream = state.format->streams[i];
    if (stream->id != 0x200)
      continue;
    if (stream->codecpar->codec_type == AVMEDIA_TYPE_UNKNOWN && !state.saw_unknown) {
      state.saw_unknown = true;
      if (state.late_pressure)
        state.held = 8 * 1024 * 1024 - state.audio_retained;
    }
    if (state.saw_unknown && !state.transition_seen && kind == AVMEDIA_TYPE_AUDIO &&
        stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      state.transition_seen = true;
  }
  const int64_t limit = kind == AVMEDIA_TYPE_AUDIO ? 8 * 1024 * 1024 : 16 * 1024 * 1024;
  auto held = kind == AVMEDIA_TYPE_VIDEO ? (state.late_pressure ? 0 : state.held)
              : kind == AVMEDIA_TYPE_AUDIO && state.late_pressure ? state.held
                                                                  : 0;
  if (state.reject || (state.reject_after && state.calls > state.reject_after))
    return AVERROR(ENOBUFS);
  if (projected + held > limit && kind == AVMEDIA_TYPE_AUDIO)
    return AVERROR(ENOBUFS);
  if (projected + held > limit && held) {
    state.held = held = 0;
    ++state.reclaims;
  }
  state.peak = std::max(state.peak, projected + held);
  return projected + held <= limit ? 0 : AVERROR(ENOBUFS);
}
#endif
} // namespace

int main(int argc, char **argv) {
  if (argc < 3 || argc > 4)
    return 2;
  Admission admission;
  const bool late = argc == 4 && !std::strcmp(argv[3], "late");
  const bool poison = argc == 4 && !std::strcmp(argv[3], "poison");
  const bool callback =
      late || poison ||
      (argc == 4 && (!std::strcmp(argv[3], "reject") || !std::strcmp(argv[3], "reclaim")));
  admission.reject_after = poison ? 40 : 0;
  admission.late_pressure = late;
  if (late)
    admission.held = 0;
  admission.reject = callback && !std::strcmp(argv[3], "reject");
  const bool limit_reject = argc == 4 && !std::strcmp(argv[3], "limit-reject");
  const bool setter = argc == 4 && !std::strcmp(argv[3], "setter");
  bool setter_rejected = false;
  AVFormatContext *format = avformat_alloc_context();
  admission.format = format;
#if KIRINO_COMPRESSED_ADMISSION
  if (callback && avformat_set_compressed_buffer_admission(format, admit, &admission) < 0)
    return 2;
#else
  if (callback)
    return 2;
#endif
  if (avformat_open_input(&format, argv[1], av_find_input_format("mpegts"), nullptr) < 0)
    return 2;
#if KIRINO_COMPRESSED_ADMISSION
  if (poison) {
    const int first = avformat_find_stream_info(format, nullptr);
    const int calls = admission.calls;
    std::fprintf(stderr, "first_info=%d admissions=%d\n", first, calls);
    const int64_t position = avio_tell(format->pb), read = format->pb->bytes_read;
    avformat_set_compressed_buffer_admission(format, nullptr, nullptr);
    avformat_flush(format);
    bool terminal = first == AVERROR(ENOBUFS), empty = true;
    AVPacket *packet = av_packet_alloc();
    for (int i = 0; i < 3; ++i) {
      terminal &= avformat_find_stream_info(format, nullptr) == AVERROR(ENOBUFS);
      terminal &= av_read_frame(format, packet) == AVERROR(ENOBUFS);
      empty &= !packet->buf && !packet->data && !packet->size;
      av_packet_unref(packet);
    }
    const bool no_input = avio_tell(format->pb) == position && format->pb->bytes_read == read;
    std::printf(
        "{\"first_info\":%d,\"admissions\":%d,\"terminal\":%s,\"empty\":%s,\"no_input\":%s}\n",
        first, calls, terminal ? "true" : "false", empty ? "true" : "false",
        no_input ? "true" : "false");
    av_packet_free(&packet);
    avformat_close_input(&format);
    return terminal && empty && no_input && calls == 41 && admission.calls == calls ? 0 : 1;
  }
#endif
  const auto limit = std::strtoll(argv[2], nullptr, 10);
  AVPacket *packet = av_packet_alloc();
  int result = 0, packets = 0, largest = 0;
  int64_t peak = 0;
  for (int step = 0; step < 10000; ++step) {
    for (unsigned i = 0; i < format->nb_streams; ++i)
      if ((result = avformat_set_stream_buffer_limit(format, i, limit)) < 0)
        break;
    if (result < 0)
      break;
    result = av_read_frame(format, packet);
    if (result < 0)
      break;
    ++packets;
    if (setter && packets == 1) {
      setter_rejected =
          avformat_set_stream_buffer_limit(format, packet->stream_index, 65536) == AVERROR(ENOBUFS);
    }
    largest = std::max(largest, packet->size);
    av_packet_unref(packet);
    admission.audio_retained = 0;
    for (unsigned i = 0; i < format->nb_streams; ++i) {
      int64_t buffered = 0, late = 0;
      if (avformat_stream_retirement_status(format, i, &buffered, &late) < 0)
        return 3;
      peak = std::max(peak, buffered);
      if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        admission.audio_retained += buffered;
    }
  }
  std::printf(
      "{\"status\":%d,\"packets\":%d,\"largest\":%d,\"peak\":%lld,\"limit\":%lld,\"admissions\":%d,"
      "\"reclaims\":%d,\"projected_peak\":%lld,\"saw_unknown\":%s,\"transition_seen\":%s}\n",
      result, packets, largest, (long long)peak, (long long)limit, admission.calls,
      admission.reclaims, (long long)admission.peak, admission.saw_unknown ? "true" : "false",
      admission.transition_seen ? "true" : "false");
  av_packet_free(&packet);
  avformat_close_input(&format);
  if (late)
    return result == AVERROR(ENOBUFS) && admission.saw_unknown && admission.transition_seen &&
                   admission.reclaims == 0
               ? 0
               : 1;
  if (limit_reject)
    return result == AVERROR(ENOBUFS) && packets == 0 ? 0 : 1;
  if (admission.reject)
    return result == AVERROR(ENOBUFS) && admission.calls > 0 && packets == 0 ? 0 : 1;
  return result == AVERROR_EOF && largest > 700000 && peak <= limit &&
                 (!setter || setter_rejected) &&
                 (!callback || (admission.calls > 0 && admission.reclaims == 1 &&
                                admission.peak <= 16 * 1024 * 1024))
             ? 0
             : 1;
}
