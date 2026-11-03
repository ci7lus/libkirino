// SPDX-License-Identifier: MPL-2.0
#include "decoder_internal.hpp"

namespace kirino::decode {
namespace {
KirinoAudioChannel channel(AVChannel value) {
  switch (value) {
  case AV_CHAN_FRONT_LEFT:
    return KIRINO_CHANNEL_FRONT_LEFT;
  case AV_CHAN_FRONT_RIGHT:
    return KIRINO_CHANNEL_FRONT_RIGHT;
  case AV_CHAN_FRONT_CENTER:
    return KIRINO_CHANNEL_FRONT_CENTER;
  case AV_CHAN_LOW_FREQUENCY:
    return KIRINO_CHANNEL_LFE;
  case AV_CHAN_BACK_LEFT:
    return KIRINO_CHANNEL_BACK_LEFT;
  case AV_CHAN_BACK_RIGHT:
    return KIRINO_CHANNEL_BACK_RIGHT;
  case AV_CHAN_SIDE_LEFT:
    return KIRINO_CHANNEL_SIDE_LEFT;
  case AV_CHAN_SIDE_RIGHT:
    return KIRINO_CHANNEL_SIDE_RIGHT;
  case AV_CHAN_FRONT_LEFT_OF_CENTER:
    return KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER;
  case AV_CHAN_FRONT_RIGHT_OF_CENTER:
    return KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER;
  case AV_CHAN_BACK_CENTER:
    return KIRINO_CHANNEL_BACK_CENTER;
  case AV_CHAN_TOP_CENTER:
    return KIRINO_CHANNEL_TOP_CENTER;
  case AV_CHAN_TOP_FRONT_LEFT:
    return KIRINO_CHANNEL_TOP_FRONT_LEFT;
  case AV_CHAN_TOP_FRONT_CENTER:
    return KIRINO_CHANNEL_TOP_FRONT_CENTER;
  case AV_CHAN_TOP_FRONT_RIGHT:
    return KIRINO_CHANNEL_TOP_FRONT_RIGHT;
  case AV_CHAN_TOP_BACK_LEFT:
    return KIRINO_CHANNEL_TOP_BACK_LEFT;
  case AV_CHAN_TOP_BACK_CENTER:
    return KIRINO_CHANNEL_TOP_BACK_CENTER;
  case AV_CHAN_TOP_BACK_RIGHT:
    return KIRINO_CHANNEL_TOP_BACK_RIGHT;
  case AV_CHAN_LOW_FREQUENCY_2:
    return KIRINO_CHANNEL_LFE2;
  case AV_CHAN_TOP_SIDE_LEFT:
    return KIRINO_CHANNEL_TOP_SIDE_LEFT;
  case AV_CHAN_TOP_SIDE_RIGHT:
    return KIRINO_CHANNEL_TOP_SIDE_RIGHT;
  case AV_CHAN_BOTTOM_FRONT_CENTER:
    return KIRINO_CHANNEL_BOTTOM_FRONT_CENTER;
  case AV_CHAN_BOTTOM_FRONT_LEFT:
    return KIRINO_CHANNEL_BOTTOM_FRONT_LEFT;
  case AV_CHAN_BOTTOM_FRONT_RIGHT:
    return KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT;
  default:
    return KIRINO_CHANNEL_UNKNOWN;
  }
}
} // namespace

void describe_audio(KirinoFrame &output, size_t maximum) {
  auto *frame = output.native;
  auto &v = output.view;
  v.channels = frame->ch_layout.nb_channels;
  v.sample_count = frame->nb_samples;
  v.sample_rate = frame->sample_rate;
  if (v.channels < 1 || size_t(v.channels) > kirino::max_audio_channels || v.sample_rate <= 0 ||
      v.sample_count <= 0)
    throw Error{KIRINO_UNSUPPORTED};
  auto format = static_cast<AVSampleFormat>(frame->format);
  v.planar = av_sample_fmt_is_planar(format) != 0;
  switch (av_get_packed_sample_fmt(format)) {
  case AV_SAMPLE_FMT_FLT:
    v.sample_format = KIRINO_SAMPLE_F32;
    break;
  case AV_SAMPLE_FMT_S16:
    v.sample_format = KIRINO_SAMPLE_S16;
    break;
  case AV_SAMPLE_FMT_S32:
    v.sample_format = KIRINO_SAMPLE_S32;
    break;
  case AV_SAMPLE_FMT_DBL:
    v.sample_format = KIRINO_SAMPLE_F64;
    break;
  case AV_SAMPLE_FMT_U8:
    v.sample_format = KIRINO_SAMPLE_U8;
    break;
  default:
    throw Error{KIRINO_UNSUPPORTED};
  }
  v.audio_layout = KIRINO_LAYOUT_UNKNOWN;
  if (frame->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC) {
    AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO, stereo = AV_CHANNEL_LAYOUT_STEREO,
                    back = AV_CHANNEL_LAYOUT_5POINT1_BACK, side = AV_CHANNEL_LAYOUT_5POINT1,
                    arib = AV_CHANNEL_LAYOUT_22POINT2;
    v.audio_layout =
        av_channel_layout_compare(&frame->ch_layout, &mono) == 0     ? KIRINO_LAYOUT_MONO
        : av_channel_layout_compare(&frame->ch_layout, &stereo) == 0 ? KIRINO_LAYOUT_STEREO
        : av_channel_layout_compare(&frame->ch_layout, &back) == 0   ? KIRINO_LAYOUT_5_1_BACK
        : av_channel_layout_compare(&frame->ch_layout, &side) == 0   ? KIRINO_LAYOUT_5_1_SIDE
        : av_channel_layout_compare(&frame->ch_layout, &arib) == 0   ? KIRINO_LAYOUT_22_2
                                                                     : KIRINO_LAYOUT_CUSTOM;
  }
  for (int n = 0; n < v.channels; ++n)
    output.channels[n] = channel(av_channel_layout_channel_from_index(&frame->ch_layout, n));
  v.channel_order = output.channels.data();
  v.plane_count = v.planar ? size_t(v.channels) : 1;
  auto bytes = av_get_bytes_per_sample(format);
  auto step = bytes * (v.planar ? 1 : v.channels);
  size_t size = size_t(v.sample_count) * size_t(step);
  if (size > maximum / v.plane_count)
    throw Error{KIRINO_LIMIT};
  for (size_t n = 0; n < v.plane_count; ++n) {
    if (!frame->extended_data[n])
      throw Error{KIRINO_INVALID_DATA};
    output.planes[n] = {frame->extended_data[n], size, step};
  }
  v.planes = output.planes.data();
}
} // namespace kirino::decode
