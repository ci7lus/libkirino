// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "decode/decoder_internal.hpp"
extern "C" {
#include <libavformat/avformat.h>
}
#include <iostream>
#include <memory>
#include <vector>

using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;

static std::vector<Frame> decode(const KirinoTrackView &track,
                                 const std::vector<std::unique_ptr<KirinoPacket>> &packets,
                                 KirinoVideoBudget *budget, KirinoDecodePath path, int width,
                                 int height, int depth, int primaries, int transfer) {
  KirinoDecodeConfig config{};
  config.video_budget = budget;
  config.video_path = path;
  config.epoch = 7;
  KirinoDecoder *raw = nullptr;
  KirinoDecodeFailure failure{};
  CHECK_EQ(kirino_decoder_create(&track, &config, &raw, &failure), KIRINO_OK);
  Decoder decoder(raw, kirino_decoder_destroy);
  std::vector<Frame> frames;
  auto receive = [&] {
    for (;;) {
      KirinoFrame *output = nullptr;
      auto result = kirino_decoder_receive(raw, &output);
      if (result == KIRINO_AGAIN || result == KIRINO_END)
        return;
      CHECK_EQ(result, KIRINO_OK);
      frames.emplace_back(output, kirino_frame_release);
      const auto &v = *kirino_frame_view(output);
      CHECK_EQ(v.width, width);
      CHECK_EQ(v.height, height);
      CHECK_EQ(v.bit_depth, depth);
      CHECK_EQ(v.colour_primaries, primaries);
      CHECK_EQ(v.colour_transfer, transfer);
      CHECK_EQ(v.colour_matrix, 9);
      CHECK_EQ(v.colour_range, KIRINO_RANGE_LIMITED);
      CHECK_EQ(v.chroma_location, KIRINO_CHROMA_LEFT);
      CHECK_EQ(v.field_order, KIRINO_FIELD_PROGRESSIVE);
      CHECK_EQ(v.epoch, 7u);
      CHECK(v.pts.valid && v.source_pts.valid && v.duration.valid);
      CHECK_EQ(av_compare_ts(v.duration.value, {1, v.duration.timescale}, 1001, {1, 60000}), 0);
      CHECK_EQ(v.source_position.observation.acquisition_epoch, 1u);
      CHECK_EQ(av_compare_ts(v.source_pts.value, {1, v.source_pts.timescale},
                             int64_t(frames.size() - 1) * 1001, {1, 60000}),
               0);
      const auto packet = std::find_if(packets.begin(), packets.end(), [&](const auto &p) {
        return av_compare_ts(p->view.pts.value, {1, p->view.pts.timescale}, v.source_pts.value,
                             {1, v.source_pts.timescale}) == 0;
      });
      CHECK(packet != packets.end());
      CHECK_EQ(v.source_dts.value, (*packet)->view.dts.value);
      CHECK_EQ(v.source_dts.timescale, (*packet)->view.dts.timescale);
      CHECK_EQ(v.source_duration.value, (*packet)->view.duration.value);
      CHECK_EQ(v.source_duration.timescale, (*packet)->view.duration.timescale);
      CHECK_EQ(v.source_position.physical_offset, (*packet)->view.physical_offset);
      const auto &first = *kirino_frame_view(frames.front().get());
      CHECK_EQ(av_rescale_q(v.pts.value, {1, v.pts.timescale}, {1, 60000}) -
                   av_rescale_q(first.pts.value, {1, first.pts.timescale}, {1, 60000}),
               int64_t(frames.size() - 1) * 1001);
      if (path == KIRINO_DECODE_REQUIRE_HARDWARE) {
        CHECK(v.hardware);
        CHECK(decoder->hardware_session);
        CHECK_EQ(v.plane_count, 0u);
      } else {
        CHECK(!v.hardware);
        CHECK_EQ(v.pixel_format, depth == 10 ? KIRINO_PIXEL_YUV420P10LE : KIRINO_PIXEL_YUV420P);
        CHECK_EQ(v.plane_count, 3u);
        CHECK(v.planes[0].data && v.planes[0].stride >= width * (depth == 10 ? 2 : 1));
      }
    }
  };
  for (const auto &packet : packets) {
    auto result = kirino_decoder_send(raw, packet.get());
    while (result == KIRINO_AGAIN) {
      receive();
      result = kirino_decoder_send(raw, packet.get());
    }
    if (result != KIRINO_OK) {
      failure = kirino_decoder_failure(raw);
      std::cout << "send=" << result << " reason=" << failure.reason
                << " native=" << failure.native_code << std::endl;
    }
    CHECK_EQ(result, KIRINO_OK);
    receive();
  }
  auto result = kirino_decoder_drain(raw);
  while (result == KIRINO_AGAIN) {
    receive();
    result = kirino_decoder_drain(raw);
  }
  CHECK_EQ(result, KIRINO_OK);
  receive();
  CHECK_EQ(frames.size(), 3u);
  kirino_decoder_reset(raw, 8);
  return frames;
}

struct HEVCFixture {
  std::unique_ptr<AVFormatContext, void (*)(AVFormatContext *)> owned{
      nullptr, [](AVFormatContext *p) { avformat_close_input(&p); }};
  KirinoTrackView track{};
  std::vector<std::unique_ptr<KirinoPacket>> packets;
  int width, height, depth, primaries, transfer;

  explicit HEVCFixture(const char *path) {
    AVFormatContext *input = nullptr;
    CHECK_EQ(avformat_open_input(&input, path, nullptr, nullptr), 0);
    owned.reset(input);
    CHECK_EQ(avformat_find_stream_info(input, nullptr), 0);
    CHECK_EQ(input->nb_streams, 1u);
    const auto *stream = input->streams[0];
    CHECK_EQ(stream->codecpar->codec_id, AV_CODEC_ID_HEVC);
    track.id = {{1}, 1};
    track.service = {{1}, 1};
    track.observation = {{1}, 1};
    track.configuration_revision = 1;
    track.kind = KIRINO_MEDIA_VIDEO;
    track.codec = KIRINO_CODEC_HEVC;
    track.time_base_num = stream->time_base.num;
    track.time_base_den = stream->time_base.den;
    track.codec_config = stream->codecpar->extradata;
    track.codec_config_size = stream->codecpar->extradata_size;
    for (;;) {
      auto packet = std::make_unique<KirinoPacket>();
      packet->native = av_packet_alloc();
      CHECK(packet->native);
      auto result = av_read_frame(input, packet->native);
      if (result == AVERROR_EOF)
        break;
      CHECK_EQ(result, 0);
      auto &v = packet->view;
      v.track = track.id;
      v.observation = track.observation;
      v.configuration_revision = 1;
      v.codec = track.codec;
      v.epoch = 7;
      v.physical_offset = packet->native->pos;
      auto time = [&](int64_t value) {
        return KirinoTime{value * stream->time_base.num, stream->time_base.den, 7, true};
      };
      v.pts = time(packet->native->pts);
      v.dts = time(packet->native->dts);
      v.duration = time(packet->native->duration);
      packets.push_back(std::move(packet));
    }
    CHECK_EQ(packets.size(), 3u);
    width = stream->codecpar->width;
    height = stream->codecpar->height;
    const auto *description =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(stream->codecpar->format));
    CHECK(description);
    depth = description->comp[0].depth;
    primaries = stream->codecpar->color_primaries == 2 ? -1 : stream->codecpar->color_primaries;
    transfer = stream->codecpar->color_trc == 2 ? -1 : stream->codecpar->color_trc;
  }

  std::vector<Frame> frames(KirinoVideoBudget *budget, KirinoDecodePath path) const {
    return decode(track, packets, budget, path, width, height, depth, primaries, transfer);
  }
};
