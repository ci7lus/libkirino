// SPDX-License-Identifier: MPL-2.0
#include "KirinoFrameBridge.h"
#include "api/frame_internal.hpp"
#include "api/status_boundary.hpp"
#include "audio_downmix.hpp"
#include <AudioToolbox/AudioToolbox.h>
extern "C" {
#include <libswresample/swresample.h>
}
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

namespace {
template <class T> struct CFGuard {
  T value = nullptr;

  ~CFGuard() {
    if (value)
      CFRelease(value);
  }
};
} // namespace

// 22.2 labels follow the CoreAudio CICP_13 expansion by position. FFmpeg's
// 22.2 FL/FR are the +-60 degree pair (aacdec CPE2, output first), which
// CICP_13 positions 1/2 expand to LeftWide/RightWide; FLc/FRc are the +-30
// degree pair at positions 7/8, Left/Right. The two LFE positions are LFE2
// and LFE3, so a 22.2 frame keeps both LFE channels distinct.
static AudioChannelLabel channel_label(KirinoAudioChannel channel, bool arib) {
  switch (channel) {
  case KIRINO_CHANNEL_FRONT_LEFT:
    return arib ? kAudioChannelLabel_LeftWide : kAudioChannelLabel_Left;
  case KIRINO_CHANNEL_FRONT_RIGHT:
    return arib ? kAudioChannelLabel_RightWide : kAudioChannelLabel_Right;
  case KIRINO_CHANNEL_FRONT_CENTER:
    return kAudioChannelLabel_Center;
  case KIRINO_CHANNEL_LFE:
    return arib ? kAudioChannelLabel_LFE2 : kAudioChannelLabel_LFEScreen;
  case KIRINO_CHANNEL_BACK_LEFT:
    return kAudioChannelLabel_RearSurroundLeft;
  case KIRINO_CHANNEL_BACK_RIGHT:
    return kAudioChannelLabel_RearSurroundRight;
  case KIRINO_CHANNEL_SIDE_LEFT:
    return arib ? kAudioChannelLabel_LeftSideSurround : kAudioChannelLabel_LeftSurround;
  case KIRINO_CHANNEL_SIDE_RIGHT:
    return arib ? kAudioChannelLabel_RightSideSurround : kAudioChannelLabel_RightSurround;
  case KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER:
    return arib ? kAudioChannelLabel_Left : kAudioChannelLabel_LeftWide;
  case KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER:
    return arib ? kAudioChannelLabel_Right : kAudioChannelLabel_RightWide;
  case KIRINO_CHANNEL_BACK_CENTER:
    return kAudioChannelLabel_CenterSurround;
  case KIRINO_CHANNEL_TOP_CENTER:
    return kAudioChannelLabel_TopCenterSurround;
  case KIRINO_CHANNEL_TOP_FRONT_LEFT:
    return kAudioChannelLabel_VerticalHeightLeft;
  case KIRINO_CHANNEL_TOP_FRONT_CENTER:
    return kAudioChannelLabel_VerticalHeightCenter;
  case KIRINO_CHANNEL_TOP_FRONT_RIGHT:
    return kAudioChannelLabel_VerticalHeightRight;
  case KIRINO_CHANNEL_TOP_BACK_LEFT:
    return kAudioChannelLabel_LeftTopRear;
  case KIRINO_CHANNEL_TOP_BACK_CENTER:
    return kAudioChannelLabel_CenterTopRear;
  case KIRINO_CHANNEL_TOP_BACK_RIGHT:
    return kAudioChannelLabel_RightTopRear;
  case KIRINO_CHANNEL_LFE2:
    return kAudioChannelLabel_LFE3;
  case KIRINO_CHANNEL_TOP_SIDE_LEFT:
    return kAudioChannelLabel_LeftTopMiddle;
  case KIRINO_CHANNEL_TOP_SIDE_RIGHT:
    return kAudioChannelLabel_RightTopMiddle;
  case KIRINO_CHANNEL_BOTTOM_FRONT_CENTER:
    return kAudioChannelLabel_CenterBottom;
  case KIRINO_CHANNEL_BOTTOM_FRONT_LEFT:
    return kAudioChannelLabel_LeftBottom;
  case KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT:
    return kAudioChannelLabel_RightBottom;
  default:
    return kAudioChannelLabel_Unknown;
  }
}

namespace kirino::apple {
KirinoStatus downmix_pcm(const AVFrame *native, const KirinoFrameView &v, const KirinoAudioMix &mix,
                         kirino::decode::MixTarget target, std::vector<float> &out) {
  const auto matrix =
      kirino::decode::downmix_matrix(mix, v.channel_order, v.channels, v.audio_layout, target);
  if (!native || !matrix)
    return KIRINO_UNSUPPORTED;
  const AVChannelLayout five = AV_CHANNEL_LAYOUT_5POINT1, two = AV_CHANNEL_LAYOUT_STEREO;
  const auto &layout = target == kirino::decode::MixTarget::surround ? five : two;
  SwrContext *raw = nullptr;
  auto cleanup = [](SwrContext *p) { swr_free(&p); };
  if (swr_alloc_set_opts2(&raw, &layout, AV_SAMPLE_FMT_FLT, v.sample_rate, &native->ch_layout,
                          static_cast<AVSampleFormat>(native->format), v.sample_rate, 0,
                          nullptr) < 0)
    return KIRINO_NO_MEMORY;
  std::unique_ptr<SwrContext, decltype(cleanup)> context(raw, cleanup);
  // The explicit matrix replaces swresample's automatic one, which drops
  // most 22.2 positions; no rematrix volume or normalisation applies.
  if (swr_set_matrix(raw, matrix->data(), int(kirino::decode::mix_inputs)) < 0 || swr_init(raw) < 0)
    return KIRINO_UNSUPPORTED;
  out.assign(size_t(v.sample_count) * size_t(layout.nb_channels), 0.f);
  uint8_t *destination[] = {reinterpret_cast<uint8_t *>(out.data())};
  const uint8_t *source[kirino::max_audio_channels]{};
  for (size_t i = 0; i < v.plane_count; ++i)
    source[i] = native->extended_data[i];
  // Equal rates: the whole frame converts with no delayed tail.
  if (swr_convert(raw, destination, v.sample_count, source, v.sample_count) != v.sample_count)
    return KIRINO_IO_ERROR;
  // ARIB STD-B21 6.2.1(7-1): an overload must not wrap. Clip at full scale
  // here, before and independent of the downstream user gain.
  for (auto &sample : out)
    sample = std::isfinite(sample) ? std::clamp(sample, -1.f, 1.f) : 0.f;
  return KIRINO_OK;
}
} // namespace kirino::apple

static KirinoStatus copy_direct_pcm(const AVFrame *native, const KirinoFrameView &v,
                                    std::vector<float> &pcm) {
  pcm.resize(size_t(v.sample_count) * v.channels);
  if (native->format == AV_SAMPLE_FMT_FLT ||
      (native->format == AV_SAMPLE_FMT_FLTP && v.channels == 1)) {
    std::memcpy(pcm.data(), native->extended_data[0], pcm.size() * sizeof(float));
    return KIRINO_OK;
  }
  if (native->format == AV_SAMPLE_FMT_FLTP) {
    for (int channel = 0; channel < v.channels; ++channel) {
      const auto *plane = reinterpret_cast<const float *>(native->extended_data[channel]);
      for (size_t i = 0; i < size_t(v.sample_count); ++i)
        pcm[i * v.channels + channel] = plane[i];
    }
    return KIRINO_OK;
  }
  SwrContext *raw = nullptr;
  auto cleanup = [](SwrContext *p) { swr_free(&p); };
  if (swr_alloc_set_opts2(&raw, &native->ch_layout, AV_SAMPLE_FMT_FLT, v.sample_rate,
                          &native->ch_layout, static_cast<AVSampleFormat>(native->format),
                          v.sample_rate, 0, nullptr) < 0)
    return KIRINO_NO_MEMORY;
  std::unique_ptr<SwrContext, decltype(cleanup)> context(raw, cleanup);
  if (swr_init(raw) < 0)
    return KIRINO_UNSUPPORTED;
  uint8_t *destination[] = {reinterpret_cast<uint8_t *>(pcm.data())};
  const uint8_t *source[kirino::max_audio_channels]{};
  for (size_t i = 0; i < v.plane_count; ++i)
    source[i] = native->extended_data[i];
  if (swr_convert(raw, destination, v.sample_count, source, v.sample_count) != v.sample_count)
    return KIRINO_IO_ERROR;
  return KIRINO_OK;
}

KirinoStatus kirino::apple::copy_audio_sample(const KirinoFrame *frame,
                                              KirinoAppleAudioOutput output,
                                              const KirinoAudioMix *proven_mix,
                                              CMSampleBufferRef *out,
                                              KirinoAppleFailureDetail *failure) {
  if (failure)
    *failure = {};
  auto platform_failure = [&](OSStatus code, KirinoStatus status) {
    if (failure)
      *failure = {KIRINO_APPLE_FAILURE_FRAME_CONVERSION,
                  status,
                  KIRINO_OK,
                  KIRINO_APPLE_PLATFORM_OS_STATUS,
                  code,
                  false,
                  true,
                  {}};
    return status;
  };
  if (!out || output < KIRINO_APPLE_AUDIO_DIRECT || output > KIRINO_APPLE_AUDIO_STEREO)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  auto *native = kirino::apple::native_frame(frame);
  auto *view = kirino_frame_view(frame);
  KirinoAudioMix mix{};
  if (!native || !view || view->kind != KIRINO_MEDIA_AUDIO || !view->pts.valid)
    return KIRINO_INVALID_DATA;
  if (proven_mix)
    mix = *proven_mix;
  else if (kirino_frame_audio_mix(frame, &mix) != KIRINO_OK)
    return KIRINO_INVALID_DATA;
  const auto &v = *view;
  if (v.channels < 1 || size_t(v.channels) > kirino::max_audio_channels || v.sample_count < 1 ||
      v.sample_rate < 1 || v.audio_layout == KIRINO_LAYOUT_UNKNOWN)
    return KIRINO_UNSUPPORTED;
  // Any other layout passes when every channel has its own known label.
  if (v.audio_layout == KIRINO_LAYOUT_CUSTOM) {
    std::array<AudioChannelLabel, kirino::max_audio_channels> labels{};
    for (int i = 0; i < v.channels; ++i) {
      labels[i] = channel_label(v.channel_order[i], false);
      if (labels[i] == kAudioChannelLabel_Unknown ||
          std::find(labels.begin(), labels.begin() + i, labels[i]) != labels.begin() + i)
        return KIRINO_UNSUPPORTED;
    }
  }
  const int limit = output == KIRINO_APPLE_AUDIO_SURROUND ? 6
                    : output == KIRINO_APPLE_AUDIO_STEREO ? 2
                                                          : 24;
  const bool convert = v.channels > limit;
  return kirino::api::boundary([&] {
    std::vector<float> pcm;
    std::array<AudioChannelLabel, kirino::max_audio_channels> labels{};
    int channels = v.channels;
    if (convert) {
      const auto target = output == KIRINO_APPLE_AUDIO_SURROUND
                              ? kirino::decode::MixTarget::surround
                              : kirino::decode::MixTarget::stereo;
      if (auto status = kirino::apple::downmix_pcm(native, v, mix, target, pcm);
          status != KIRINO_OK)
        return status;
      static constexpr KirinoAudioChannel surround[] = {
          KIRINO_CHANNEL_FRONT_LEFT, KIRINO_CHANNEL_FRONT_RIGHT, KIRINO_CHANNEL_FRONT_CENTER,
          KIRINO_CHANNEL_LFE,        KIRINO_CHANNEL_SIDE_LEFT,   KIRINO_CHANNEL_SIDE_RIGHT};
      channels = target == kirino::decode::MixTarget::surround ? 6 : 2;
      for (int i = 0; i < channels; ++i)
        labels[i] = channel_label(surround[i], false);
    } else {
      if (auto status = copy_direct_pcm(native, v, pcm); status != KIRINO_OK)
        return status;
      for (int i = 0; i < v.channels; ++i)
        labels[i] = channel_label(v.channel_order[i], v.audio_layout == KIRINO_LAYOUT_22_2);
    }
    AudioStreamBasicDescription asbd{};
    asbd.mSampleRate = v.sample_rate;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    asbd.mFramesPerPacket = 1;
    asbd.mChannelsPerFrame = channels;
    asbd.mBitsPerChannel = 32;
    asbd.mBytesPerFrame = asbd.mBytesPerPacket = channels * sizeof(float);
    std::vector<uint8_t> layout_bytes(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                      channels * sizeof(AudioChannelDescription));
    auto *layout = reinterpret_cast<AudioChannelLayout *>(layout_bytes.data());
    layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    layout->mNumberChannelDescriptions = channels;
    for (int i = 0; i < channels; ++i)
      layout->mChannelDescriptions[i].mChannelLabel = labels[i];
    CFGuard<CMAudioFormatDescriptionRef> format;
    auto platform = CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, layout_bytes.size(),
                                                   layout, 0, nullptr, nullptr, &format.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_UNSUPPORTED);
    const auto bytes = pcm.size() * sizeof(float);
    CFGuard<CMBlockBufferRef> block;
    platform =
        CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes, kCFAllocatorDefault,
                                           nullptr, 0, bytes, 0, &block.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_NO_MEMORY);
    platform = CMBlockBufferReplaceDataBytes(pcm.data(), block.value, 0, bytes);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_IO_ERROR);
    CMSampleTimingInfo timing{CMTimeMake(1, v.sample_rate),
                              CMTimeMake(v.pts.value, v.pts.timescale), kCMTimeInvalid};
    size_t sample_size = asbd.mBytesPerFrame;
    CFGuard<CMSampleBufferRef> sample;
    platform =
        CMSampleBufferCreateReady(kCFAllocatorDefault, block.value, format.value, v.sample_count, 1,
                                  &timing, 1, &sample_size, &sample.value);
    if (platform != noErr)
      return platform_failure(platform, KIRINO_IO_ERROR);
    *out = sample.value;
    sample.value = nullptr;
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_apple_copy_audio_sample(const KirinoFrame *frame,
                                                       KirinoAppleAudioOutput output,
                                                       CMSampleBufferRef *out,
                                                       KirinoAppleFailureDetail *failure) {
  return kirino::apple::copy_audio_sample(frame, output, nullptr, out, failure);
}
