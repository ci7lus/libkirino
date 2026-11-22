// SPDX-License-Identifier: MPL-2.0
#include "adts_inspection.hpp"
#include "demux_internal.hpp"
#include <chrono>
#include <map>
#include <set>

namespace {
void clear_metadata(AVCodecParameters &p) {
  p.width = p.height = p.sample_rate = 0;
  p.sample_aspect_ratio = {0, 1};
  p.color_primaries = AVCOL_PRI_UNSPECIFIED;
  p.color_trc = AVCOL_TRC_UNSPECIFIED;
  p.color_space = AVCOL_SPC_UNSPECIFIED;
  p.color_range = AVCOL_RANGE_UNSPECIFIED;
  p.format = -1;
  if (p.codec_type == AVMEDIA_TYPE_VIDEO || p.codec_type == AVMEDIA_TYPE_AUDIO) {
    p.profile = AV_PROFILE_UNKNOWN;
    p.level = AV_LEVEL_UNKNOWN;
    p.framerate = {0, 1};
  }
  av_channel_layout_uninit(&p.ch_layout);
}

struct Parser {
  AVCodecContext *context = nullptr;
  AVCodecParserContext *parser = nullptr;

  explicit Parser(const AVCodecParameters &p) {
    context = avcodec_alloc_context3(nullptr);
    if (!context)
      throw std::bad_alloc{};
    if (avcodec_parameters_to_context(context, &p) < 0) {
      avcodec_free_context(&context);
      throw std::bad_alloc{};
    }
    parser = av_parser_init(p.codec_id);
  }

  ~Parser() {
    av_parser_close(parser);
    avcodec_free_context(&context);
  }
};
} // namespace

namespace kirino::demux {
struct HeaderInspection {
  std::map<int, std::unique_ptr<Parser>> parsers;
  std::set<int> observed;
  std::unique_ptr<AVPacket, void (*)(AVPacket *)> packet{av_packet_alloc(),
                                                         [](AVPacket *p) { av_packet_free(&p); }};
  bool ended = false;

  HeaderInspection() {
    if (!packet)
      throw std::bad_alloc{};
  }
};

void HeaderInspectionDeleter::operator()(HeaderInspection *p) const { delete p; }
} // namespace kirino::demux

KirinoStatus KirinoDemux::read_header_packet() {
  if (!headers)
    headers.reset(new kirino::demux::HeaderInspection);
  auto &h = *headers;
  if (h.ended)
    return KIRINO_END;
  auto *packet = h.packet.get();
  av_packet_unref(packet);
  ++header_packets_read;
  int rc = av_read_frame(format, packet);
  if (io.interrupted())
    return io.status();
  if (rc == AVERROR_EOF) {
    timing.media_ended = true;
    h.ended = true;
    return KIRINO_END;
  }
  if (rc < 0)
    return error(rc);
  catalog_position = io.physical_position(packet->pos);
  const auto mapped = map_packet_time(*packet);
  if (mapped != KIRINO_OK)
    return mapped;
  observe_timing(*packet);
  auto *stream = format->streams[packet->stream_index];
  auto &p = *stream->codecpar;
  if (h.observed.insert(packet->stream_index).second)
    clear_metadata(p);
  if (catalog_inspection)
    observe_header_audio(*packet);
  if (p.codec_id == AV_CODEC_ID_AAC &&
      kirino::demux::inspect_adts({packet->data, size_t(packet->size)})) {
    const auto profile = packet->data[2] >> 6;
    const bool mpeg2 = packet->data[1] & 0x08;
    p.profile = mpeg2 && profile == 3 ? AV_PROFILE_UNKNOWN : profile;
  }
  if ((p.codec_id == AV_CODEC_ID_H264 || p.codec_id == AV_CODEC_ID_HEVC ||
       p.codec_id == AV_CODEC_ID_MPEG2VIDEO) &&
      packet->size <= 1024 * 1024) {
    auto found = h.parsers.find(packet->stream_index);
    if (found == h.parsers.end()) {
      if (h.parsers.size() >= 256)
        return KIRINO_LIMIT;
      found = h.parsers.emplace(packet->stream_index, std::make_unique<Parser>(p)).first;
    }
    auto &parser = *found->second;
    if (parser.parser) {
      int remaining = packet->size;
      const uint8_t *cursor = packet->data;
      while (remaining > 0) {
        uint8_t *out = nullptr;
        int size = 0;
        int used = av_parser_parse2(parser.parser, parser.context, &out, &size, cursor, remaining,
                                    packet->pts, packet->dts, packet->pos);
        if (used < 0 || used > remaining)
          return KIRINO_INVALID_DATA;
        if (parser.parser->width > 0 && parser.parser->height > 0) {
          parser.context->width = parser.parser->width;
          parser.context->height = parser.parser->height;
          avcodec_parameters_from_context(&p, parser.context);
        }
        if (!used)
          break;
        cursor += used;
        remaining -= used;
      }
    }
  }
  av_packet_unref(packet);
  return KIRINO_OK;
}

KirinoStatus KirinoDemux::inspect_header_packet() {
  io.begin(config.max_recovery_bytes, config.max_recovery_milliseconds);

  struct End {
    kirino::SourceIO &io;

    ~End() { io.end(); }
  } end{io};

  return read_header_packet();
}

KirinoStatus KirinoDemux::inspect_headers() {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(config.max_prepare_milliseconds / 2);
  for (size_t count = 0;
       count < header_initial_packets && std::chrono::steady_clock::now() < deadline; ++count) {
    if (uint64_t(std::max<int64_t>(0, avio->bytes_read)) + 32768 >= config.max_prepare_bytes)
      break;
    auto status = read_header_packet();
    if (status == KIRINO_END)
      break;
    if (status != KIRINO_OK)
      return status;
    if (timing_inspection && timing_endpoint_ready())
      break;
  }
  for (unsigned i = 0; i < format->nb_streams; ++i)
    if (!headers || !headers->observed.contains(int(i)))
      clear_metadata(*format->streams[i]->codecpar);
  catalog_position = io.physical_position(avio_tell(avio));
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *p = format->programs[i];
    if ((!requested_sid || p->program_num == requested_sid) && p->nb_stream_indexes) {
      selected_service = uint16_t(p->program_num);
      return KIRINO_OK;
    }
  }
  return KIRINO_INVALID_DATA;
}
