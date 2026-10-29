// SPDX-License-Identifier: MPL-2.0
#include "decoder_internal.hpp"
#include "timing/clock_map.hpp"
#include <algorithm>
#include <climits>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
using namespace kirino::decode;

namespace {
void require(int result) {
  if (result < 0)
    throw Error{status(result)};
}

KirinoTime time_value(int64_t value, AVRational base, uint64_t epoch) {
  if (value == AV_NOPTS_VALUE || base.num <= 0 || base.den <= 0)
    return {0, 0, epoch, false};
  if (value > INT64_MAX / base.num || value < INT64_MIN / base.num)
    throw Error{KIRINO_LIMIT};
  return {value * base.num, base.den, epoch, true};
}

AVPixelFormat select_format(AVCodecContext *context, const AVPixelFormat *formats) {
  auto *decoder = static_cast<KirinoDecoder *>(context->opaque);
  for (auto p = formats; *p != AV_PIX_FMT_NONE; ++p)
    if (*p == AV_PIX_FMT_VIDEOTOOLBOX)
      return *p;
  if (decoder->config.video_path == KIRINO_DECODE_REQUIRE_HARDWARE)
    return AV_PIX_FMT_NONE;
  for (auto p = formats; *p != AV_PIX_FMT_NONE; ++p) {
    auto *d = av_pix_fmt_desc_get(*p);
    if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL))
      return *p;
  }
  return AV_PIX_FMT_NONE;
}

AVCodecID codec_id(KirinoCodec codec) {
  switch (codec) {
  case KIRINO_CODEC_MPEG2VIDEO:
    return AV_CODEC_ID_MPEG2VIDEO;
  case KIRINO_CODEC_H264:
    return AV_CODEC_ID_H264;
  case KIRINO_CODEC_AAC:
    return AV_CODEC_ID_AAC;
  default:
    return AV_CODEC_ID_NONE;
  }
}

std::optional<int64_t> ticks(KirinoTime time, AVRational base) {
  if (!time.valid)
    return std::nullopt;
  return av_rescale_q(time.value, {1, time.timescale}, base);
}
} // namespace

namespace kirino::decode {
KirinoStatus status(int value) {
  if (value >= 0)
    return KIRINO_OK;
  if (value == AVERROR(EAGAIN))
    return KIRINO_AGAIN;
  if (value == AVERROR_EOF)
    return KIRINO_END;
  if (value == AVERROR(ENOMEM))
    return KIRINO_NO_MEMORY;
  if (value == AVERROR_INVALIDDATA || value == AVERROR(EINVAL))
    return KIRINO_INVALID_DATA;
  if (value == AVERROR(ENOSYS) || value == AVERROR_DECODER_NOT_FOUND || value == AVERROR(ENOTSUP))
    return KIRINO_UNSUPPORTED;
  if (value == AVERROR_EXTERNAL || value == AVERROR_BUG || value == AVERROR_BUG2)
    return KIRINO_IO_ERROR;
  if (value == AVERROR_PATCHWELCOME)
    return KIRINO_UNSUPPORTED;
  if (value >= -4095)
    return KIRINO_IO_ERROR;
  return KIRINO_INVALID_DATA;
}

static KirinoStatus coded_data_status(int value, KirinoCodec codec) {
  // FFmpeg AAC reports a truncated PCE channel map as bare -1.
  return codec == KIRINO_CODEC_AAC && value == -1 ? KIRINO_INVALID_DATA : status(value);
}

void describe_video(KirinoFrame &output, size_t maximum) {
  auto *frame = output.native;
  auto &v = output.view;
  v.width = frame->width;
  v.height = frame->height;
  if (v.width < 1 || v.height < 1 || v.width > 1920 || v.height > 1080)
    throw Error{KIRINO_UNSUPPORTED};
  auto format = static_cast<AVPixelFormat>(frame->format);
  const auto *description = av_pix_fmt_desc_get(format);
  if (!description)
    throw Error{KIRINO_UNSUPPORTED};
  v.hardware = (description->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
  if (v.hardware && frame->hw_frames_ctx) {
    auto *frames = reinterpret_cast<AVHWFramesContext *>(frame->hw_frames_ctx->data);
    description = av_pix_fmt_desc_get(frames->sw_format);
  }
  v.bit_depth = description && description->nb_components ? description->comp[0].depth : 0;
  if (v.bit_depth > 8 || frame->color_trc == AVCOL_TRC_SMPTE2084 ||
      frame->color_trc == AVCOL_TRC_ARIB_STD_B67)
    throw Error{KIRINO_UNSUPPORTED};
  v.field_order = !(frame->flags & AV_FRAME_FLAG_INTERLACED)       ? KIRINO_FIELD_PROGRESSIVE
                  : (frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) ? KIRINO_FIELD_TOP_FIRST
                                                                   : KIRINO_FIELD_BOTTOM_FIRST;
  if (frame->sample_aspect_ratio.num > 0 && frame->sample_aspect_ratio.den > 0) {
    v.sar_num = frame->sample_aspect_ratio.num;
    v.sar_den = frame->sample_aspect_ratio.den;
  }
  v.colour_range = frame->color_range == AVCOL_RANGE_MPEG   ? KIRINO_RANGE_LIMITED
                   : frame->color_range == AVCOL_RANGE_JPEG ? KIRINO_RANGE_FULL
                                                            : KIRINO_RANGE_UNKNOWN;
  v.colour_primaries =
      frame->color_primaries == AVCOL_PRI_UNSPECIFIED ? -1 : int(frame->color_primaries);
  v.colour_transfer = frame->color_trc == AVCOL_TRC_UNSPECIFIED ? -1 : int(frame->color_trc);
  v.colour_matrix = frame->colorspace == AVCOL_SPC_UNSPECIFIED ? -1 : int(frame->colorspace);
  switch (frame->chroma_location) {
  case AVCHROMA_LOC_LEFT:
    v.chroma_location = KIRINO_CHROMA_LEFT;
    break;
  case AVCHROMA_LOC_CENTER:
    v.chroma_location = KIRINO_CHROMA_CENTER;
    break;
  case AVCHROMA_LOC_TOPLEFT:
    v.chroma_location = KIRINO_CHROMA_TOP_LEFT;
    break;
  case AVCHROMA_LOC_TOP:
    v.chroma_location = KIRINO_CHROMA_TOP;
    break;
  case AVCHROMA_LOC_BOTTOMLEFT:
    v.chroma_location = KIRINO_CHROMA_BOTTOM_LEFT;
    break;
  case AVCHROMA_LOC_BOTTOM:
    v.chroma_location = KIRINO_CHROMA_BOTTOM;
    break;
  default:
    v.chroma_location = KIRINO_CHROMA_UNKNOWN;
  }
  if (v.hardware) {
    if (size_t(v.width) * size_t(v.height) * 2 > maximum)
      throw Error{KIRINO_LIMIT};
    v.pixel_format = KIRINO_PIXEL_HARDWARE;
    return;
  }
  switch (format) {
  case AV_PIX_FMT_YUV420P:
  case AV_PIX_FMT_YUVJ420P:
    v.pixel_format = KIRINO_PIXEL_YUV420P;
    v.plane_count = 3;
    break;
  case AV_PIX_FMT_NV12:
    v.pixel_format = KIRINO_PIXEL_NV12;
    v.plane_count = 2;
    break;
  case AV_PIX_FMT_BGRA:
    v.pixel_format = KIRINO_PIXEL_BGRA;
    v.plane_count = 1;
    break;
  default:
    throw Error{KIRINO_UNSUPPORTED};
  }
  size_t total = 0;
  for (size_t plane = 0; plane < v.plane_count; ++plane) {
    auto height = plane ? ((v.height + 1) / 2) : v.height;
    if (frame->linesize[plane] <= 0 || !frame->data[plane])
      throw Error{KIRINO_INVALID_DATA};
    auto size = size_t(frame->linesize[plane]) * size_t(height);
    if (size > maximum - total)
      throw Error{KIRINO_LIMIT};
    total += size;
    output.planes[plane] = {frame->data[plane], size, frame->linesize[plane]};
  }
  v.planes = output.planes.data();
}
} // namespace kirino::decode

KirinoDecoder::KirinoDecoder(const KirinoTrackView &t, KirinoDecodeConfig c)
    : track(t), config(c), epoch(c.epoch),
      timestamps({{uint32_t(t.time_base_num), uint32_t(t.time_base_den)},
                  t.transport.kind == KIRINO_TRANSPORT_TS && t.time_base_num == 1 &&
                          t.time_base_den == 90000
                      ? std::optional<uint8_t>{33}
                      : std::nullopt}) {
  if (t.codec_config_size)
    extra.assign(t.codec_config, t.codec_config + t.codec_config_size);
  track.codec_config = extra.data();
  if (!config.max_packet_bytes)
    config.max_packet_bytes = 8 * 1024 * 1024;
  if (!config.max_frame_bytes)
    config.max_frame_bytes = 64 * 1024 * 1024;
}

KirinoStatus KirinoDecoder::initialize() {
  auto id = codec_id(track.codec);
  auto *codec = avcodec_find_decoder(id);
  if (!codec)
    return KIRINO_UNSUPPORTED;
  context = avcodec_alloc_context3(codec);
  if (!context)
    return KIRINO_NO_MEMORY;
  context->pkt_timebase = {track.time_base_num, track.time_base_den};
  context->thread_count = 1;
  context->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
  context->max_pixels = 4096 * 2160;
  context->max_samples = 1024 * 1024;
  if (!extra.empty()) {
    context->extradata =
        static_cast<uint8_t *>(av_mallocz(extra.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!context->extradata)
      return KIRINO_NO_MEMORY;
    std::memcpy(context->extradata, extra.data(), extra.size());
    context->extradata_size = int(extra.size());
  }
  if (track.kind == KIRINO_MEDIA_AUDIO) {
    require(av_opt_set(context->priv_data, "dual_mono_mode",
                       config.aac_selection == KIRINO_AAC_MAIN  ? "main"
                       : config.aac_selection == KIRINO_AAC_SUB ? "sub"
                                                                : "both",
                       0));
  } else if (config.video_path != KIRINO_DECODE_SOFTWARE) {
    AVBufferRef *device = nullptr;
    auto result =
        av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0);
    if (result < 0 && config.video_path == KIRINO_DECODE_REQUIRE_HARDWARE)
      return KIRINO_UNSUPPORTED;
    if (result >= 0) {
      context->hw_device_ctx = device;
      context->opaque = this;
      context->get_format = select_format;
    }
  }
  return status(avcodec_open2(context, codec, nullptr));
}

KirinoStatus KirinoDecoder::send(const KirinoPacket *packet) {
  if (!packet || !packet->native || !context)
    return KIRINO_INVALID_DATA;
  if (packet->view.epoch != epoch)
    return KIRINO_CANCELLED;
  if (packet->view.track.source.value != track.id.source.value ||
      packet->view.track.value != track.id.value ||
      packet->view.observation.source.value != track.observation.source.value ||
      packet->view.observation.acquisition_epoch != track.observation.acquisition_epoch ||
      packet->view.configuration_revision != track.configuration_revision ||
      packet->view.codec != track.codec)
    return KIRINO_INVALID_DATA;
  if (draining)
    return KIRINO_END;
  if (packet->native->size <= 0)
    return KIRINO_INVALID_DATA;
  if (size_t(packet->native->size) > config.max_packet_bytes)
    return KIRINO_LIMIT;
  auto *raw = av_packet_clone(packet->native);
  if (!raw)
    return KIRINO_NO_MEMORY;
  std::unique_ptr<AVPacket, void (*)(AVPacket *)> owned(raw,
                                                        [](AVPacket *p) { av_packet_free(&p); });
  auto candidate = timestamps;
  kirino::time::TimestampOutput mapped;
  auto base = AVRational{track.time_base_num, track.time_base_den};
  auto result = candidate.normalize({ticks(packet->view.pts, base), ticks(packet->view.dts, base),
                                     ticks(packet->view.duration, base), false},
                                    mapped);
  if (result != kirino::time::NormalizeStatus::ok)
    return KIRINO_INVALID_DATA;
  raw->pts = mapped.pts_ticks.value_or(AV_NOPTS_VALUE);
  raw->dts = mapped.dts_ticks.value_or(AV_NOPTS_VALUE);
  raw->duration = mapped.duration_ticks.value_or(0);
  raw->time_base = base;
  av_buffer_unref(&raw->opaque_ref);
  auto metadata = std::make_unique<PacketTime>(
      PacketTime{packet->view.pts, packet->view.dts, packet->view.duration, epoch,
                 packet->source_position(), packet->clock});
  raw->opaque_ref = av_buffer_create(
      reinterpret_cast<uint8_t *>(metadata.get()), sizeof(PacketTime),
      [](void *, uint8_t *data) { delete reinterpret_cast<PacketTime *>(data); }, nullptr, 0);
  if (!raw->opaque_ref)
    return KIRINO_NO_MEMORY;
  metadata.release();
  auto value = avcodec_send_packet(context, raw);
  if (value >= 0)
    timestamps = candidate;
  auto classified = coded_data_status(value, track.codec);
  if (classified == KIRINO_INVALID_DATA)
    next_pts = {};
  return classified;
}

void KirinoDecoder::timing(KirinoFrame &output) {
  auto *frame = output.native;
  auto &v = output.view;
  auto base = frame->time_base.num > 0 && frame->time_base.den > 0 ? frame->time_base
                                                                   : context->pkt_timebase;
  v.epoch = epoch;
  v.source_position = {{}, -1};
  std::shared_ptr<const KirinoClockEvidence> evidence;
  if (frame->opaque_ref && frame->opaque_ref->size >= sizeof(PacketTime)) {
    const auto &metadata = *reinterpret_cast<const PacketTime *>(frame->opaque_ref->data);
    if (metadata.epoch != epoch)
      throw Error{KIRINO_CANCELLED};
    v.source_position = metadata.source_position;
    v.source_pts = metadata.pts;
    v.source_dts = metadata.dts;
    v.source_duration = metadata.duration;
    evidence = metadata.clock;
  }
  if (frame->pts != AV_NOPTS_VALUE)
    v.pts = time_value(frame->pts, base, epoch);
  else if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
    v.pts = time_value(frame->best_effort_timestamp, base, epoch);
    v.pts_estimated = true;
  } else if (next_pts.valid) {
    v.pts = next_pts;
    v.pts_estimated = true;
  }
  if (v.kind == KIRINO_MEDIA_AUDIO)
    v.duration = {v.sample_count, v.sample_rate, epoch, true};
  else if (frame->duration > 0)
    v.duration = time_value(frame->duration, base, epoch);
  else if (v.source_duration.valid && v.source_duration.value > 0)
    v.duration = v.source_duration;
  else if (context->framerate.num > 0 && context->framerate.den > 0) {
    v.duration = {context->framerate.den, context->framerate.num, epoch, true};
    v.duration_estimated = true;
  }
  next_pts = {};
  if (!v.pts_estimated)
    output.clock =
        kirino::timing::bind_media_clock(std::move(evidence), v.pts, v.duration, epoch, 0, true);
  if (v.pts.valid && v.duration.valid) {
    auto scale = int64_t(v.pts.timescale) / std::gcd(v.pts.timescale, v.duration.timescale) *
                 v.duration.timescale;
    if (scale <= INT32_MAX) {
      auto pts = time_value(v.pts.value, {int(scale / v.pts.timescale), int(scale)}, epoch);
      auto duration =
          time_value(v.duration.value, {int(scale / v.duration.timescale), int(scale)}, epoch);
      if (duration.value > 0 && pts.value <= INT64_MAX - duration.value)
        next_pts = {pts.value + duration.value, int(scale), epoch, true};
    }
  }
}

KirinoStatus KirinoDecoder::receive(KirinoFrame **result) {
  auto output = std::make_unique<KirinoFrame>();
  output->native = av_frame_alloc();
  if (!output->native)
    return KIRINO_NO_MEMORY;
  auto value = avcodec_receive_frame(context, output->native);
  if (value < 0) {
    auto classified = coded_data_status(value, track.codec);
    if (classified == KIRINO_INVALID_DATA)
      next_pts = {};
    return classified;
  }
  if (output->native->flags & AV_FRAME_FLAG_CORRUPT) {
    next_pts = {};
    return KIRINO_INVALID_DATA;
  }
  output->view.kind = track.kind;
  if (track.kind == KIRINO_MEDIA_VIDEO) {
    describe_video(*output, config.max_frame_bytes);
    if (config.video_path == KIRINO_DECODE_REQUIRE_HARDWARE && !output->view.hardware)
      return KIRINO_UNSUPPORTED;
  } else
    describe_audio(*output, config.max_frame_bytes);
  timing(*output);
  const auto &v = output->view;
  std::array<int64_t, 32> signature{
      v.kind,          v.width,           v.height,       v.pixel_format,     v.field_order,
      v.sar_num,       v.sar_den,         v.colour_range, v.colour_primaries, v.colour_transfer,
      v.colour_matrix, v.chroma_location, v.sample_rate,  v.channels,         v.sample_format,
      v.planar,        v.audio_layout,    v.bit_depth,    v.hardware};
  for (int n = 0; n < v.channels; ++n)
    signature[20 + n] = output->channels[n];
  if (!format || *format != signature) {
    if (format_id == UINT64_MAX)
      return KIRINO_LIMIT;
    ++format_id;
    format = signature;
  }
  output->view.format_id = format_id;
  *result = output.release();
  return KIRINO_OK;
}

KirinoStatus KirinoDecoder::drain() {
  if (draining)
    return KIRINO_OK;
  auto value = avcodec_send_packet(context, nullptr);
  if (value >= 0 || value == AVERROR_EOF)
    draining = true;
  return status(value);
}

void KirinoDecoder::reset(uint64_t target) {
  avcodec_flush_buffers(context);
  epoch = target;
  draining = false;
  timestamps.reset();
  next_pts = {};
  format.reset();
}
