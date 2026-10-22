// SPDX-License-Identifier: MPL-2.0
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/samplefmt.h>
#include <libavutil/sha.h>
}

#ifndef KIRINO_RETIREMENT_API
#define KIRINO_RETIREMENT_API 0
#endif

namespace {
struct Stream {
  AVCodecContext *decoder{};
  AVSHA *pcm_sha{};
  int pid{};
  int frames{};
  std::int64_t samples{};
  int boundary_frames{};
  std::int64_t boundary_samples{};
  int seal_packets{};
  int eof_packet_index{-1};
  std::vector<std::int64_t> pts;

  ~Stream() {
    avcodec_free_context(&decoder);
    av_free(pcm_sha);
  }
};

void check(int result, const char *operation) {
  if (result < 0) {
    char error[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(result, error, sizeof(error));
    std::fprintf(stderr, "%s: %s\n", operation, error);
    std::exit(2);
  }
}

void receive(Stream &stream, AVFrame *frame) {
  int result;
  while ((result = avcodec_receive_frame(stream.decoder, frame)) >= 0) {
    ++stream.frames;
    stream.samples += frame->nb_samples;
    if (frame->nb_samples) {
      const auto format = static_cast<AVSampleFormat>(frame->format);
      const int planes = av_sample_fmt_is_planar(format) ? frame->ch_layout.nb_channels : 1;
      const int bytes = frame->nb_samples * av_get_bytes_per_sample(format) *
                        (planes == 1 ? frame->ch_layout.nb_channels : 1);
      for (int plane = 0; plane < planes; ++plane)
        av_sha_update(stream.pcm_sha, frame->extended_data[plane], bytes);
    }
    stream.pts.push_back(frame->best_effort_timestamp);
    av_frame_unref(frame);
  }
  if (result != AVERROR(EAGAIN) && result != AVERROR_EOF)
    check(result, "receive frame");
}

void send(Stream &stream, AVPacket *packet, AVFrame *frame) {
  int result = avcodec_send_packet(stream.decoder, packet);
  if (result == AVERROR_INVALIDDATA)
    return;
  if (result == AVERROR_EOF && !packet)
    return;
  check(result, "send packet");
  receive(stream, frame);
}

#if KIRINO_RETIREMENT_API
int interrupted(void *opaque) { return *static_cast<int *>(opaque); }

int transport_probe(const char *path) {
  AVFormatContext *format{};
  check(avformat_open_input(&format, path, av_find_input_format("mpegts"), nullptr),
        "open transport");
  AVPacket *packet = av_packet_alloc();
  AVPacket *tail = av_packet_alloc();
  int old_index{-1};
  int replacement_index{-1};
  int unrelated_packets{};
  int tail_packets{};
  bool sealed{};
  bool no_io{true};
  bool cancelled{};
  bool idempotent{};
  bool default_limit_rejected{};
  int result;
  while ((result = av_read_frame(format, packet)) >= 0) {
    const int index = packet->stream_index;
    const int pid = format->streams[index]->id;
    if (pid == 0x200) {
      if (old_index < 0)
        old_index = index;
      else if (index != old_index)
        replacement_index = index;
    }
    if (pid == 0x100) {
      ++unrelated_packets;
      if (!sealed && old_index >= 0) {
        const auto position = avio_tell(format->pb);
        int cancel = 1;
        format->interrupt_callback = {interrupted, &cancel};
        cancelled = avformat_seal_stream(format, old_index, tail) == AVERROR_EXIT;
        cancel = 0;
        while ((result = avformat_seal_stream(format, old_index, tail)) >= 0) {
          if (tail->stream_index != old_index)
            return 5;
          ++tail_packets;
          av_packet_unref(tail);
        }
        check(result == AVERROR_EOF ? 0 : result, "transport seal");
        idempotent = avformat_seal_stream(format, old_index, tail) == AVERROR_EOF;
        no_io &= avio_tell(format->pb) == position;
        format->interrupt_callback = {};
        sealed = true;
      }
    }
    av_packet_unref(packet);
  }
  check(result == AVERROR_EOF ? 0 : result, "transport read");
  std::int64_t retained{}, late{};
  check(avformat_stream_retirement_status(format, old_index, &retained, &late), "late status");
  idempotent &= avformat_seal_stream(format, old_index, tail) == AVERROR_EOF;
  check(avio_seek(format->pb, 0, SEEK_SET) < 0 ? AVERROR(EIO) : 0, "seek byte zero");
  check(avformat_flush(format), "flush after seek");
  bool resumed{};
  for (int n = 0; n < 1000 && av_read_frame(format, packet) >= 0; ++n) {
    resumed |= format->streams[packet->stream_index]->id == 0x200;
    av_packet_unref(packet);
    if (resumed)
      break;
  }
  avformat_close_input(&format);

  check(avformat_open_input(&format, path, av_find_input_format("mpegts"), nullptr),
        "open bounded transport");
  for (unsigned index = 0; index < format->nb_streams; ++index)
    check(avformat_set_stream_buffer_limit(format, index, 65536), "set transport limit");
  for (int n = 0; n < 10000; ++n) {
    result = av_read_frame(format, packet);
    av_packet_unref(packet);
    if (result < 0) {
      default_limit_rejected = result == AVERROR(ENOBUFS);
      break;
    }
  }
  std::printf("{\"old_index\":%d,\"reuse_index\":%d,\"unrelated_packets\":%d,\"tail_packets\":%d,"
              "\"late_bytes\":%lld,\"no_io\":%s,\"idempotent\":%s,\"cancelled\":%s,\"seek_"
              "resumed\":%s,\"limit_rejected\":%s}\n",
              old_index, replacement_index, unrelated_packets, tail_packets,
              static_cast<long long>(late), no_io ? "true" : "false", idempotent ? "true" : "false",
              cancelled ? "true" : "false", resumed ? "true" : "false",
              default_limit_rejected ? "true" : "false");
  avformat_close_input(&format);
  av_packet_free(&packet);
  av_packet_free(&tail);
  return 0;
}

int recycle_probe(const char *path, std::size_t retention = 0) {
  AVFormatContext *format = avformat_alloc_context();
  format->max_streams = 256;
  check(avformat_open_input(&format, path, av_find_input_format("mpegts"), nullptr),
        "open recycle transport");
  AVPacket *packet = av_packet_alloc();
  AVPacket *tail = av_packet_alloc();
  int current_index{-1};
  int current_pid{-1};
  int transitions{};
  int max_streams{};
  bool no_io{true};
  bool rejects_open{true};
  bool idempotent{true};
  std::deque<int> closed;
  int result;
  while ((result = av_read_frame(format, packet)) >= 0) {
    const int index = packet->stream_index;
    const int pid = format->streams[index]->id;
    max_streams = std::max(max_streams, static_cast<int>(format->nb_streams));
    if (current_index >= 0 && current_pid != pid) {
      const auto position = avio_tell(format->pb);
#if KIRINO_RETIREMENT_API >= 2
      rejects_open &= avformat_forget_stream_retirement(format, current_index) == AVERROR(EBUSY);
#endif
      while ((result = avformat_seal_stream(format, current_index, tail)) >= 0)
        av_packet_unref(tail);
      check(result == AVERROR_EOF ? 0 : result, "recycle seal");
#if KIRINO_RETIREMENT_API >= 2
      closed.push_back(current_index);
      if (closed.size() > retention) {
        check(avformat_forget_stream_retirement(format, closed.front()), "forget retirement");
        idempotent &= avformat_forget_stream_retirement(format, closed.front()) == 0;
        closed.pop_front();
      }
#endif
      no_io &= avio_tell(format->pb) == position;
      ++transitions;
    }
    current_index = index;
    current_pid = pid;
    av_packet_unref(packet);
  }
  std::int64_t retained{}, late{};
#if KIRINO_RETIREMENT_API >= 2
  check(avformat_stream_retirement_status(format, -1, &retained, &late), "aggregate late status");
#endif
  std::printf("{\"transitions\":%d,\"max_streams\":%d,\"read_status\":%d,\"source_eof\":%s,\"no_"
              "io\":%s,\"rejects_open_forget\":%s,\"idempotent_forget\":%s,\"late_bytes\":%lld}\n",
              transitions, max_streams, result, result == AVERROR_EOF ? "true" : "false",
              no_io ? "true" : "false", rejects_open ? "true" : "false",
              idempotent ? "true" : "false", static_cast<long long>(late));
  avformat_close_input(&format);
  av_packet_free(&packet);
  av_packet_free(&tail);
  return 0;
}
#endif
} // namespace

int main(int argc, char **argv) {
  if (argc < 2)
    return 2;
#if KIRINO_RETIREMENT_API
  if (argc == 3 && std::string_view(argv[1]) == "--transport")
    return transport_probe(argv[2]);
  if (argc == 3 && std::string_view(argv[1]) == "--recycle")
    return recycle_probe(argv[2]);
  if (argc == 3 && std::string_view(argv[1]) == "--recycle-delayed")
    return recycle_probe(argv[2], 2);
#endif
  bool seal{true};
  std::set<int> old_pids, new_pids;
  for (int argument = 2; argument < argc; ++argument) {
    const auto option = std::string_view(argv[argument]);
    if (option == "--no-seal")
      seal = false;
    else if ((option == "--old-pid" || option == "--new-pid") && argument + 1 < argc) {
      const int pid = std::strtol(argv[++argument], nullptr, 0);
      (option == "--old-pid" ? old_pids : new_pids).insert(pid);
    } else
      return 2;
  }
  if (old_pids.empty() || new_pids.empty())
    return 2;
  AVFormatContext *format{};
  AVDictionary *options{};
  av_log_set_level(AV_LOG_ERROR);
  av_dict_set(&options, "scan_all_pmts", "1", 0);
  av_dict_set(&options, "merge_pmt_versions", "0", 0);
  check(avformat_open_input(&format, argv[1], nullptr, &options), "open input");
  av_dict_free(&options);
  check(avformat_find_stream_info(format, nullptr), "stream info");
  AVPacket *packet = av_packet_alloc();
  AVFrame *frame = av_frame_alloc();
  std::map<int, std::unique_ptr<Stream>> streams;
  auto get_stream = [&](int index) -> Stream * {
    auto &value = streams[index];
    if (value)
      return value.get();
    AVStream *source = format->streams[index];
    if (source->codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
        source->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
      return nullptr;
    const AVCodec *codec = avcodec_find_decoder(source->codecpar->codec_id);
    if (!codec)
      return nullptr;
    value = std::make_unique<Stream>();
    value->pid = source->id;
    value->decoder = avcodec_alloc_context3(codec);
    value->pcm_sha = av_sha_alloc();
    check(av_sha_init(value->pcm_sha, 256), "initialize PCM hash");
    check(avcodec_parameters_to_context(value->decoder, source->codecpar), "copy codec");
    value->decoder->pkt_timebase = source->time_base;
    check(avcodec_open2(value->decoder, codec, nullptr), "open decoder");
    return value.get();
  };
  bool boundary{};
  bool no_io{true};
  bool idempotent{true};
  std::int64_t retained_peak{};
  int packet_index{};
  int boundary_packet_index{-1};
  std::int64_t boundary_position{-1};
  int result;
  while ((result = av_read_frame(format, packet)) >= 0) {
    ++packet_index;
    int pid = format->streams[packet->stream_index]->id;
    if (!boundary && new_pids.contains(pid)) {
      boundary = true;
      boundary_packet_index = packet_index;
      boundary_position = avio_tell(format->pb);
      AVPacket *tail = av_packet_alloc();
      for (auto &[index, stream] : streams) {
        if (!stream || !old_pids.contains(stream->pid))
          continue;
#if KIRINO_RETIREMENT_API
        if (seal) {
          std::int64_t retained{}, late{};
          check(avformat_stream_retirement_status(format, index, &retained, &late),
                "retirement status");
          retained_peak = std::max(retained_peak, retained);
          while ((result = avformat_seal_stream(format, index, tail)) >= 0) {
            if (tail->stream_index != index)
              return 3;
            ++stream->seal_packets;
            send(*stream, tail, frame);
            av_packet_unref(tail);
          }
          if (result != AVERROR_EOF)
            check(result, "seal stream");
          stream->eof_packet_index = packet_index;
          idempotent &= avformat_seal_stream(format, index, tail) == AVERROR_EOF;
          no_io &= avio_tell(format->pb) == boundary_position;
          check(avformat_stream_retirement_status(format, index, &retained, &late),
                "sealed status");
          if (retained != 0)
            return 4;
          send(*stream, nullptr, frame);
        }
#else
        (void)seal;
#endif
        stream->boundary_frames = stream->frames;
        stream->boundary_samples = stream->samples;
      }
      av_packet_free(&tail);
    }
    if (Stream *stream = get_stream(packet->stream_index))
      send(*stream, packet, frame);
    av_packet_unref(packet);
  }
  if (result != AVERROR_EOF)
    check(result, "read frame");
  for (auto &[index, stream] : streams)
    if (stream)
      send(*stream, nullptr, frame);
  std::printf("{\"api\":%d,\"no_io\":%s,\"idempotent\":%s,\"retained_peak\":%lld,\"boundary_"
              "packet\":%d,\"boundary_position\":%lld,\"total_packets\":%d,\"streams\":[",
              KIRINO_RETIREMENT_API, no_io ? "true" : "false", idempotent ? "true" : "false",
              static_cast<long long>(retained_peak), boundary_packet_index,
              static_cast<long long>(boundary_position), packet_index);
  bool comma{};
  for (const auto &[index, stream] : streams) {
    if (!stream)
      continue;
    if (comma)
      std::printf(",");
    comma = true;
    std::int64_t late{};
#if KIRINO_RETIREMENT_API
    std::int64_t retained{};
    check(avformat_stream_retirement_status(format, index, &retained, &late), "final status");
#endif
    std::uint8_t hash[32];
    av_sha_final(stream->pcm_sha, hash);
    char encoded[65];
    for (int byte = 0; byte < 32; ++byte)
      std::snprintf(encoded + 2 * byte, 3, "%02x", hash[byte]);
    std::printf("{\"index\":%d,\"pid\":%d,\"frames\":%d,\"samples\":%lld,\"boundary_frames\":%d,"
                "\"boundary_samples\":%lld,\"seal_packets\":%d,\"end_packet\":%d,\"late_bytes\":%"
                "lld,\"pcm_sha256\":\"%s\",\"pts\":[",
                index, stream->pid, stream->frames, static_cast<long long>(stream->samples),
                stream->boundary_frames, static_cast<long long>(stream->boundary_samples),
                stream->seal_packets, stream->eof_packet_index, static_cast<long long>(late),
                encoded);
    for (std::size_t i = 0; i < stream->pts.size(); ++i)
      std::printf("%s%lld", i ? "," : "", static_cast<long long>(stream->pts[i]));
    std::printf("]}");
  }
  std::printf("]}\n");
  av_frame_free(&frame);
  av_packet_free(&packet);
  avformat_close_input(&format);
}
