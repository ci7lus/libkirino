// SPDX-License-Identifier: MPL-2.0
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
extern "C" {
#define AVMediaType FFmpegMediaType
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#undef AVMediaType
}
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

struct Position {
  AudioChannelLabel apple;
  AVChannel ffmpeg;
  const char *cicp;
};

// Order and labels follow CoreAudioBaseTypes.h, CICP_13. The header names
// positions 1/2 "Lc Rc", but they expand to LeftWide/RightWide: the +-60
// degree pair that FFmpeg's aacdec decodes as FL/FR (CPE2) and outputs first.
// Positions 7/8 (Left/Right) are its +-30 degree FLc/FRc. LFE2/LFE3 are
// mapped to FFmpeg's first/second LFE for this synthetic permutation only.
// Real broadcast stream assignment still requires configuration and fixtures.
static constexpr std::array<Position, 24> positions{{
    {kAudioChannelLabel_LeftWide, AV_CHAN_FRONT_LEFT, "Lc"},
    {kAudioChannelLabel_RightWide, AV_CHAN_FRONT_RIGHT, "Rc"},
    {kAudioChannelLabel_Center, AV_CHAN_FRONT_CENTER, "C"},
    {kAudioChannelLabel_LFE2, AV_CHAN_LOW_FREQUENCY, "LFE2"},
    {kAudioChannelLabel_RearSurroundLeft, AV_CHAN_BACK_LEFT, "Rls"},
    {kAudioChannelLabel_RearSurroundRight, AV_CHAN_BACK_RIGHT, "Rrs"},
    {kAudioChannelLabel_Left, AV_CHAN_FRONT_LEFT_OF_CENTER, "L"},
    {kAudioChannelLabel_Right, AV_CHAN_FRONT_RIGHT_OF_CENTER, "R"},
    {kAudioChannelLabel_CenterSurround, AV_CHAN_BACK_CENTER, "Cs"},
    {kAudioChannelLabel_LFE3, AV_CHAN_LOW_FREQUENCY_2, "LFE3"},
    {kAudioChannelLabel_LeftSideSurround, AV_CHAN_SIDE_LEFT, "Lss"},
    {kAudioChannelLabel_RightSideSurround, AV_CHAN_SIDE_RIGHT, "Rss"},
    {kAudioChannelLabel_VerticalHeightLeft, AV_CHAN_TOP_FRONT_LEFT, "Vhl"},
    {kAudioChannelLabel_VerticalHeightRight, AV_CHAN_TOP_FRONT_RIGHT, "Vhr"},
    {kAudioChannelLabel_VerticalHeightCenter, AV_CHAN_TOP_FRONT_CENTER, "Vhc"},
    {kAudioChannelLabel_TopCenterSurround, AV_CHAN_TOP_CENTER, "Ts"},
    {kAudioChannelLabel_LeftTopRear, AV_CHAN_TOP_BACK_LEFT, "Ltr"},
    {kAudioChannelLabel_RightTopRear, AV_CHAN_TOP_BACK_RIGHT, "Rtr"},
    {kAudioChannelLabel_LeftTopMiddle, AV_CHAN_TOP_SIDE_LEFT, "Ltm"},
    {kAudioChannelLabel_RightTopMiddle, AV_CHAN_TOP_SIDE_RIGHT, "Rtm"},
    {kAudioChannelLabel_CenterTopRear, AV_CHAN_TOP_BACK_CENTER, "Ctr"},
    {kAudioChannelLabel_CenterBottom, AV_CHAN_BOTTOM_FRONT_CENTER, "Cb"},
    {kAudioChannelLabel_LeftBottom, AV_CHAN_BOTTOM_FRONT_LEFT, "Lb"},
    {kAudioChannelLabel_RightBottom, AV_CHAN_BOTTOM_FRONT_RIGHT, "Rb"},
}};

static NSDictionary *layout_probe(bool &valid) {
  AudioChannelLayoutTag tag = kAudioChannelLayoutTag_CICP_13;
  UInt32 size = 0;
  OSStatus info = AudioFormatGetPropertyInfo(kAudioFormatProperty_ChannelLayoutForTag, sizeof(tag),
                                             &tag, &size);
  std::vector<uint8_t> bytes(size);
  OSStatus get = info == noErr ? AudioFormatGetProperty(kAudioFormatProperty_ChannelLayoutForTag,
                                                        sizeof(tag), &tag, &size, bytes.data())
                               : info;
  auto *layout = reinterpret_cast<AudioChannelLayout *>(bytes.data());
  bool expanded = get == noErr && size >= offsetof(AudioChannelLayout, mChannelDescriptions) &&
                  layout->mNumberChannelDescriptions == positions.size();
  valid = expanded;
  AVChannelLayout native = AV_CHANNEL_LAYOUT_22POINT2;
  NSMutableArray *rows = [NSMutableArray array];
  std::array<bool, 24> seen{};
  for (size_t i = 0; i < positions.size(); ++i) {
    const auto &p = positions[i];
    int canonical = av_channel_layout_index_from_channel(&native, p.ffmpeg);
    bool label_ok = expanded && layout->mChannelDescriptions[i].mChannelLabel == p.apple;
    char name[32]{};
    av_channel_name(name, sizeof(name), p.ffmpeg);
    bool unique = canonical >= 0 && canonical < 24 && !seen[canonical];
    if (unique)
      seen[canonical] = true;
    [rows addObject:@{
      @"cicp_index" : @(i),
      @"cicp_position" : @(p.cicp),
      @"sdk_label" : expanded ? @(layout->mChannelDescriptions[i].mChannelLabel) : @(-1),
      @"expected_sdk_label" : @(p.apple),
      @"label_match" : @(label_ok),
      @"ffmpeg_name" : @(name),
      @"ffmpeg_index" : @(canonical),
      @"unique_position" : @(unique)
    }];
    if (!label_ok || !unique)
      valid = false;
  }
  return @{
    @"property_info_status" : @(info),
    @"property_status" : @(get),
    @"returned_bytes" : @(size),
    @"returned_tag" : get == noErr ? @(layout->mChannelLayoutTag) : @0,
    @"returned_descriptions" : get == noErr ? @(layout->mNumberChannelDescriptions) : @0,
    @"permutation_verified" : @(valid),
    @"positions" : rows,
    @"broadcast_stream_mapping_verified" : @NO
  };
}

static NSDictionary *mix_probe(bool &complete, bool arib_defaults = false) {
  AVChannelLayout input = AV_CHANNEL_LAYOUT_22POINT2;
  AVChannelLayout output = AV_CHANNEL_LAYOUT_5POINT1;
  constexpr size_t stride = 64;
  std::array<double, stride * stride> matrix{};
  int generated = swr_build_matrix2(&input, &output, M_SQRT1_2, M_SQRT1_2, 0, 1, 1, matrix.data(),
                                    stride, AV_MATRIX_ENCODING_NONE, nullptr);
  if (arib_defaults) {
    // ARIB STD-B32 v3.5, Part 2, 6.2.3(d), printed p.261.
    matrix.fill(0);
    generated = 0;
    const double g1 = std::pow(10., -4.5 / 20), g2 = g1, g3 = 1, g4 = std::pow(10., -6. / 20),
                 g5 = std::pow(10., -3. / 20), g6 = g5;
    auto add = [&](AVChannel out, AVChannel in, double gain) {
      int o = av_channel_layout_index_from_channel(&output, out);
      int i = av_channel_layout_index_from_channel(&input, in);
      if (o < 0 || i < 0) {
        generated = AVERROR(EINVAL);
        return;
      }
      matrix[o * stride + i] += gain;
    };
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_FRONT_CENTER, 1);
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_FRONT_LEFT_OF_CENTER, g1);
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_FRONT_RIGHT_OF_CENTER, g1);
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_TOP_FRONT_CENTER, g3);
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_TOP_CENTER, g3 * g4);
    add(AV_CHAN_FRONT_CENTER, AV_CHAN_BOTTOM_FRONT_CENTER, g3);
    for (bool right : {false, true}) {
      const AVChannel f = right ? AV_CHAN_FRONT_RIGHT : AV_CHAN_FRONT_LEFT;
      const AVChannel s = right ? AV_CHAN_SIDE_RIGHT : AV_CHAN_SIDE_LEFT;
      add(f, f, 1);
      add(f, right ? AV_CHAN_FRONT_RIGHT_OF_CENTER : AV_CHAN_FRONT_LEFT_OF_CENTER, g1);
      add(f, s, g2);
      add(f, right ? AV_CHAN_TOP_FRONT_RIGHT : AV_CHAN_TOP_FRONT_LEFT, g3);
      add(f, right ? AV_CHAN_TOP_SIDE_RIGHT : AV_CHAN_TOP_SIDE_LEFT, g3 * g2);
      add(f, right ? AV_CHAN_BOTTOM_FRONT_RIGHT : AV_CHAN_BOTTOM_FRONT_LEFT, g3);
      add(s, right ? AV_CHAN_BACK_RIGHT : AV_CHAN_BACK_LEFT, 1);
      add(s, AV_CHAN_BACK_CENTER, g5);
      add(s, s, g2);
      add(s, right ? AV_CHAN_TOP_BACK_RIGHT : AV_CHAN_TOP_BACK_LEFT, g3);
      add(s, AV_CHAN_TOP_BACK_CENTER, g3 * g5);
      add(s, right ? AV_CHAN_TOP_SIDE_RIGHT : AV_CHAN_TOP_SIDE_LEFT, g3 * g2);
      add(s, AV_CHAN_TOP_CENTER, g3 * g4);
    }
    add(AV_CHAN_LOW_FREQUENCY, AV_CHAN_LOW_FREQUENCY, g6);
    add(AV_CHAN_LOW_FREQUENCY, AV_CHAN_LOW_FREQUENCY_2, g6);
  }
  SwrContext *context = nullptr;
  int allocated = swr_alloc_set_opts2(&context, &output, AV_SAMPLE_FMT_FLT, 48000, &input,
                                      AV_SAMPLE_FMT_FLT, 48000, 0, nullptr);
  int custom = allocated >= 0 && arib_defaults ? swr_set_matrix(context, matrix.data(), stride) : 0;
  int initialized = allocated >= 0 && custom >= 0 ? swr_init(context)
                    : allocated < 0               ? allocated
                                                  : custom;
  NSMutableArray *rows = [NSMutableArray array];
  NSMutableArray *stress = [NSMutableArray array];
  NSMutableArray *integer_stress = [NSMutableArray array];
  complete = generated >= 0 && initialized >= 0;
  bool all_finite = true, matrix_matches = true;
  int covered = 0;
  constexpr int frames = 64;
  std::array<float, frames * 24> in{};
  std::array<float, frames * 6> out{};
  for (int channel = 0; channel < 24 && initialized >= 0; ++channel) {
    in.fill(0);
    out.fill(0);
    in[channel] = 1;
    const uint8_t *src[] = {reinterpret_cast<const uint8_t *>(in.data())};
    uint8_t *dst[] = {reinterpret_cast<uint8_t *>(out.data())};
    int converted = swr_convert(context, dst, frames, src, frames);
    NSMutableArray *gains = [NSMutableArray array];
    NSMutableArray *declared = [NSMutableArray array];
    bool contribution = false;
    for (int o = 0; o < 6; ++o) {
      double actual = out[o];
      all_finite &= std::isfinite(actual);
      contribution |= std::abs(actual) > 1e-8;
      const auto expected = matrix[o * stride + channel];
      matrix_matches &= std::abs(actual - expected) < 1e-6;
      [gains addObject:@(actual)];
      [declared addObject:@(expected)];
    }
    char name[32]{};
    av_channel_name(name, sizeof(name), av_channel_layout_channel_from_index(&input, channel));
    [rows addObject:@{
      @"input_index" : @(channel),
      @"input" : @(name),
      @"converted_frames" : @(converted),
      @"has_contribution" : @(contribution),
      @"actual_gains" : gains,
      @"generated_gains" : declared
    }];
    if (contribution)
      ++covered;
    complete &= converted == frames && contribution;
  }
  for (float amplitude : {0.125f, 0.25f, 1.0f, -1.0f}) {
    if (initialized < 0)
      break;
    in.fill(amplitude);
    out.fill(0);
    const uint8_t *src[] = {reinterpret_cast<const uint8_t *>(in.data())};
    uint8_t *dst[] = {reinterpret_cast<uint8_t *>(out.data())};
    int converted = swr_convert(context, dst, frames, src, frames);
    double peak = 0;
    bool finite = true;
    for (float value : out) {
      finite &= std::isfinite(value);
      peak = std::max(peak, std::abs(double(value)));
    }
    all_finite &= finite;
    [stress addObject:@{
      @"all_inputs_amplitude" : @(amplitude),
      @"converted_frames" : @(converted),
      @"finite" : @(finite),
      @"peak" : @(peak),
      @"above_full_scale" : @(peak > 1.000001)
    }];
  }
  swr_free(&context);
  if (arib_defaults) {
    int status = swr_alloc_set_opts2(&context, &output, AV_SAMPLE_FMT_S16, 48000, &input,
                                     AV_SAMPLE_FMT_FLT, 48000, 0, nullptr);
    if (status >= 0)
      status = swr_set_matrix(context, matrix.data(), stride);
    if (status >= 0)
      status = swr_init(context);
    for (float amplitude : {0.125f, 1.0f, -1.0f}) {
      if (status < 0)
        break;
      in.fill(amplitude);
      std::array<int16_t, frames * 6> integer_output{};
      const uint8_t *src[] = {reinterpret_cast<const uint8_t *>(in.data())};
      uint8_t *dst[] = {reinterpret_cast<uint8_t *>(integer_output.data())};
      int converted = swr_convert(context, dst, frames, src, frames);
      int rails = 0, peak = 0;
      for (int16_t value : integer_output) {
        rails += value == INT16_MIN || value == INT16_MAX;
        peak = std::max(peak, std::abs(int(value)));
      }
      [integer_stress addObject:@{
        @"all_inputs_amplitude" : @(amplitude),
        @"converted_frames" : @(converted),
        @"rail_samples" : @(rails),
        @"absolute_peak" : @(peak)
      }];
    }
    swr_free(&context);
  }
  complete &= all_finite && matrix_matches;
  return @{
    @"matrix_status" : @(generated),
    @"custom_matrix_status" : @(custom),
    @"mode" : arib_defaults ? @"ARIB STD-B32 v3.5 Part 2 6.2.3(d) initial defaults"
                            : @"libswresample automatic matrix",
    @"dynamic_dse_updates_verified" : @NO,
    @"allocation_status" : @(allocated),
    @"initialization_status" : @(initialized),
    @"contributing_channels" : @(covered),
    @"all_24_contribute" : @(covered == 24),
    @"all_finite" : @(all_finite),
    @"generated_matrix_matches_conversion" : @(matrix_matches),
    @"isolated_inputs" : rows,
    @"stress" : stress,
    @"output_order" : @[ @"FL", @"FR", @"FC", @"LFE", @"SL", @"SR" ],
    @"s16_stress" : integer_stress,
    @"complete_downmix" : @(complete)
  };
}

static NSDictionary *aac_configuration_probe() {
  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
  AVCodecContext *context = codec ? avcodec_alloc_context3(codec) : nullptr;
  int status = AVERROR(ENOMEM);
  int channels = 0;
  char description[128]{};
  if (context) {
    // AAC-LC, 48 kHz, channelConfiguration 13, GASpecificConfig flags zero.
    context->extradata = static_cast<uint8_t *>(av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
    if (context->extradata) {
      context->extradata[0] = 0x11;
      context->extradata[1] = 0xe8;
      context->extradata_size = 2;
      status = avcodec_open2(context, codec, nullptr);
      channels = context->ch_layout.nb_channels;
      av_channel_layout_describe(&context->ch_layout, description, sizeof(description));
    }
    avcodec_free_context(&context);
  }
  return @{
    @"audio_specific_config_hex" : @"11e8",
    @"open_status" : @(status),
    @"channels_after_open" : @(channels),
    @"layout" : @(description),
    @"decode_verified" : @NO
  };
}

static NSDictionary *renderer_probe(AudioChannelLayoutTag tag, int channels) {
  AudioStreamBasicDescription asbd{};
  asbd.mSampleRate = 48000;
  asbd.mFormatID = kAudioFormatLinearPCM;
  asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  asbd.mFramesPerPacket = 1;
  asbd.mChannelsPerFrame = channels;
  asbd.mBitsPerChannel = 32;
  asbd.mBytesPerFrame = asbd.mBytesPerPacket = channels * sizeof(float);
  AudioChannelLayout layout{};
  layout.mChannelLayoutTag = tag;
  CMAudioFormatDescriptionRef format = nullptr;
  OSStatus fs = CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, sizeof(layout), &layout,
                                               0, nullptr, nullptr, &format);
  CMBlockBufferRef block = nullptr;
  CMSampleBufferRef sample = nullptr;
  constexpr size_t frames = 1024;
  OSStatus bs = fs == noErr
                    ? CMBlockBufferCreateWithMemoryBlock(
                          kCFAllocatorDefault, nullptr, frames * asbd.mBytesPerFrame,
                          kCFAllocatorDefault, nullptr, 0, frames * asbd.mBytesPerFrame, 0, &block)
                    : fs;
  if (bs == noErr)
    bs = CMBlockBufferFillDataBytes(0, block, 0, frames * asbd.mBytesPerFrame);
  CMSampleTimingInfo timing{CMTimeMake(1, 48000), kCMTimeZero, kCMTimeInvalid};
  size_t sample_size = asbd.mBytesPerFrame;
  OSStatus ss = bs == noErr ? CMSampleBufferCreateReady(kCFAllocatorDefault, block, format, frames,
                                                        1, &timing, 1, &sample_size, &sample)
                            : bs;
  NSMutableDictionary *result = [@{
    @"channels" : @(channels),
    @"layout_tag" : @(tag),
    @"format_status" : @(fs),
    @"block_status" : @(bs),
    @"sample_status" : @(ss),
    @"audible_playback_attempted" : @NO,
    @"spatialization_verified" : @NO
  } mutableCopy];
  if (ss == noErr) {
    @try {
      AVSampleBufferAudioRenderer *renderer = [[AVSampleBufferAudioRenderer alloc] init];
      result[@"renderer_initialized"] = @(renderer != nil);
      if (renderer) {
        renderer.muted = YES;
        renderer.volume = 0;
        AVSampleBufferRenderSynchronizer *sync = [[AVSampleBufferRenderSynchronizer alloc] init];
        [sync addRenderer:renderer];
        [sync setRate:0 time:kCMTimeZero];
        result[@"status_before"] = @(renderer.status);
        [renderer enqueueSampleBuffer:sample];
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:1.0];
        while ([end timeIntervalSinceNow] > 0)
          [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
        result[@"status_after"] = @(renderer.status);
        result[@"ready_after"] = @(renderer.readyForMoreMediaData);
        result[@"synchronizer_rate"] = @(sync.rate);
        result[@"error_domain"] = renderer.error.domain ?: @"";
        result[@"error_code"] = @(renderer.error.code);
        result[@"error_description"] = renderer.error.localizedDescription ?: @"";
        result[@"pipeline_admission_observed"] =
            @(renderer.status == AVQueuedSampleBufferRenderingStatusRendering);
        [renderer flush];
      }
    } @catch (NSException *exception) {
      result[@"exception_name"] = exception.name;
      result[@"exception_reason"] = exception.reason ?: @"";
    }
  }
  if (sample)
    CFRelease(sample);
  if (block)
    CFRelease(block);
  if (format)
    CFRelease(format);
  return result;
}

int main(int argc, const char **argv) {
  @autoreleasepool {
    bool renderer = argc == 2 && std::strcmp(argv[1], "--renderer") == 0;
    if (argc > 1 && !renderer)
      return 64;
    bool labels = false, mix = false;
    NSDictionary *layout = layout_probe(labels);
    NSDictionary *downmix = mix_probe(mix);
    bool arib_mix = false;
    NSDictionary *arib_downmix = mix_probe(arib_mix, true);
    NSMutableDictionary *result = [@{
      @"schema" : @1,
      @"sdk_label_mapping" : layout,
      @"ffmpeg_version" : @(av_version_info()),
      @"aac_decoder_present" : @(avcodec_find_decoder(AV_CODEC_ID_AAC) != nullptr),
      @"aac_latm_decoder_present" : @(avcodec_find_decoder(AV_CODEC_ID_AAC_LATM) != nullptr),
      @"raw_aac_configuration" : aac_configuration_probe(),
      @"downmix" : downmix,
      @"arib_default_downmix" : arib_downmix,
      @"renderer_requested" : @(renderer),
      @"fixture_decode_verified" : @NO,
      @"multistream_sync_verified" : @NO
    } mutableCopy];
    if (renderer)
      result[@"renderers"] = @[
        renderer_probe(kAudioChannelLayoutTag_CICP_13, 24),
        renderer_probe(kAudioChannelLayoutTag_MPEG_5_1_A, 6),
        renderer_probe(kAudioChannelLayoutTag_Stereo, 2)
      ];
    result[@"all_requirements_met"] = @(labels && mix);
    NSData *json = [NSJSONSerialization dataWithJSONObject:result
                                                   options:NSJSONWritingPrettyPrinted
                                                     error:nil];
    fwrite(json.bytes, 1, json.length, stdout);
    fputc('\n', stdout);
    return labels && mix ? 0 : 2;
  }
}
