// SPDX-License-Identifier: MPL-2.0
#include "mmt/hevc_format.hpp"
#include "catalog/codec_metadata.hpp"
#include <algorithm>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixfmt.h>
}
#include <limits>
#include <memory>

namespace kirino::mmt {
namespace {
struct ParserClose {
  void operator()(AVCodecParserContext *p) const { av_parser_close(p); }
};

struct ContextFree {
  void operator()(AVCodecContext *c) const { avcodec_free_context(&c); }
};

bool decodable(int profile, AVPixelFormat format, int width, int height) {
  return (profile == AV_PROFILE_HEVC_MAIN || profile == AV_PROFILE_HEVC_MAIN_10) &&
         (format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUV420P10) && width <= 7680 &&
         height <= 4320;
}
} // namespace

std::optional<HEVCFormat> parse_hevc_format(std::span<const uint8_t> unit, Budget &budget) {
  if (unit.empty() || unit.size() > size_t(std::numeric_limits<int>::max()))
    return std::nullopt;
  const auto bytes = unit.size() + AV_INPUT_BUFFER_PADDING_SIZE;
  auto reservation = budget.reserve(StorageKind::sample, bytes);
  std::vector<uint8_t> padded(bytes, 0);
  std::copy(unit.begin(), unit.end(), padded.begin());
  std::unique_ptr<AVCodecParserContext, ParserClose> parser(av_parser_init(AV_CODEC_ID_HEVC));
  std::unique_ptr<AVCodecContext, ContextFree> context(avcodec_alloc_context3(nullptr));
  if (!parser || !context)
    return std::nullopt;
  parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
  uint8_t *output = nullptr;
  int size = 0;
  av_parser_parse2(parser.get(), context.get(), &output, &size, padded.data(), int(unit.size()),
                   AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
  if (parser->width <= 0 || parser->height <= 0)
    return std::nullopt;
  const auto format = static_cast<AVPixelFormat>(parser->format);
  HEVCFormat result{parser->width, parser->height, {KIRINO_CAPABILITY_AVAILABLE, 0}};
  result.codec_metadata = catalog::codec_metadata(AV_CODEC_ID_HEVC, context->profile,
                                                  context->level, KIRINO_EVIDENCE_HEADER);
  result.nominal_frame_rate = catalog::frame_rate(context->framerate, KIRINO_EVIDENCE_HEADER);
  if (!decodable(context->profile, format, parser->width, parser->height))
    result.capability = {KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_FORMAT};
  return result;
}
} // namespace kirino::mmt
