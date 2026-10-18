// SPDX-License-Identifier: MPL-2.0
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

void aac_header(AVCodecParameters &p, const AVPacket &packet) {
  auto *b = packet.data;
  if (packet.size < 7 || b[0] != 0xff || (b[1] & 0xf6) != 0xf0)
    return;
  const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                       22050, 16000, 12000, 11025, 8000,  7350};
  unsigned frequency = (b[2] >> 2) & 15, config = ((b[2] & 1) << 2) | (b[3] >> 6);
  unsigned length = ((b[3] & 3) << 11) | (b[4] << 3) | (b[5] >> 5);
  if (frequency >= std::size(rates) || length < 7 || length > unsigned(packet.size))
    return;
  p.sample_rate = rates[frequency];
  const uint64_t masks[] = {0,
                            AV_CH_LAYOUT_MONO,
                            AV_CH_LAYOUT_STEREO,
                            AV_CH_LAYOUT_SURROUND,
                            AV_CH_LAYOUT_4POINT0,
                            AV_CH_LAYOUT_5POINT0_BACK,
                            AV_CH_LAYOUT_5POINT1_BACK};
  if (config && config < std::size(masks)) {
    av_channel_layout_uninit(&p.ch_layout);
    av_channel_layout_from_mask(&p.ch_layout, masks[config]);
  }
}
} // namespace

KirinoStatus KirinoDemux::inspect_headers() {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(config.max_prepare_milliseconds / 2);
  std::map<int, std::unique_ptr<Parser>> parsers;
  std::set<int> observed;
  std::unique_ptr<AVPacket, void (*)(AVPacket *)> packet(av_packet_alloc(),
                                                         [](AVPacket *p) { av_packet_free(&p); });
  if (!packet)
    return KIRINO_NO_MEMORY;
  for (size_t count = 0; count < 4096 && std::chrono::steady_clock::now() < deadline; ++count) {
    if (uint64_t(std::max<int64_t>(0, avio->bytes_read)) + 32768 >= config.max_prepare_bytes)
      break;
    int rc = av_read_frame(format, packet.get());
    if (io.interrupted())
      return io.status();
    if (rc == AVERROR_EOF)
      break;
    if (rc < 0)
      return error(rc);
    auto *stream = format->streams[packet->stream_index];
    auto &p = *stream->codecpar;
    if (observed.insert(packet->stream_index).second)
      clear_metadata(p);
    if (p.codec_id == AV_CODEC_ID_AAC)
      aac_header(p, *packet);
    if ((p.codec_id == AV_CODEC_ID_H264 || p.codec_id == AV_CODEC_ID_MPEG2VIDEO) &&
        packet->size <= 1024 * 1024) {
      auto found = parsers.find(packet->stream_index);
      if (found == parsers.end()) {
        if (parsers.size() >= 256)
          return KIRINO_LIMIT;
        found = parsers.emplace(packet->stream_index, std::make_unique<Parser>(p)).first;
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
    av_packet_unref(packet.get());
  }
  for (unsigned i = 0; i < format->nb_streams; ++i)
    if (!observed.contains(int(i)))
      clear_metadata(*format->streams[i]->codecpar);
  catalog_position = io.physical_position(avio_tell(avio));
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *p = format->programs[i];
    if ((!config.service_id || p->program_num == config.service_id) && p->nb_stream_indexes) {
      selected_service = uint16_t(p->program_num);
      return KIRINO_OK;
    }
  }
  return KIRINO_INVALID_DATA;
}
