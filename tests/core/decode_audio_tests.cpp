// SPDX-License-Identifier: MPL-2.0
#include "decode_audio.hpp"
#include <filesystem>
#include <sstream>
namespace at = audio_test;

static std::string path(const char *name) {
  return std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name + ".ts";
}

void audio_gap_and_damage() {
  auto input = at::input(path("mpeg2-mono"));
  auto decoder = at::decoder(input);
  at::Output output;
  for (size_t n = 0; n < input.packets.size(); ++n) {
    if (n >= 11 && n <= 14)
      continue;
    if (n == 10) {
      auto damaged = at::clone(input.packets[n].get());
      CHECK_EQ(av_packet_make_writable(damaged->native), 0);
      std::fill_n(damaged->native->data, damaged->native->size, 0xff);
      damaged->view.payload = damaged->native->data;
      at::send(decoder.get(), damaged.get(), output);
    } else
      at::send(decoder.get(), input.packets[n].get(), output);
  }
  at::finish(decoder.get(), output);
  CHECK_GT(output.errors, 0);
  CHECK_GT(output.samples, 30000);
  int64_t max_gap = 0;
  for (size_t n = 1; n < output.pts.size(); ++n) {
    const auto &a = output.pts[n - 1];
    const auto &b = output.pts[n];
    auto gap = av_rescale_q(b.value, {1, b.timescale}, {1, 90000}) -
               av_rescale_q(a.value, {1, a.timescale}, {1, 90000});
    max_gap = std::max(max_gap, gap);
  }
  CHECK_EQ(max_gap,
           11520); // Five lost AAC frames, six 1024-sample intervals at 48 kHz.
}

void truncated_pce_recovers_audio() {
  auto input = at::input(path("mpeg2-mono"));
  auto damaged = at::clone(input.packets[10].get());
  fixture::Bytes bytes(20, 0);
  size_t bit = 0;
  auto put = [&](unsigned value, unsigned width) {
    for (unsigned n = width; n > 0; --n, ++bit)
      bytes[bit / 8] |= ((value >> (n - 1)) & 1) << (7 - bit % 8);
  };
  put(0xfff, 12); // ADTS syncword.
  put(0, 1);
  put(0, 2);
  put(1, 1); // MPEG-4, layer zero, no CRC.
  put(1, 2);
  put(3, 4);
  put(0, 1); // AAC-LC, 48 kHz, private bit.
  put(0, 3);
  put(0, 4); // Channel configuration supplied by PCE, flags.
  put(20, 13);
  put(0x7ff, 11);
  put(0, 2); // Frame length, fullness, one RDB.
  CHECK_EQ(bit, 56u);
  put(5, 3);
  put(0, 4); // ID_PCE and element_instance_tag.
  put(1, 2);
  put(3, 4); // AAC-LC and 48 kHz.
  put(15, 4);
  put(15, 4);
  put(15, 4); // Front, side and back element counts.
  put(3, 2);
  put(7, 3);
  put(15, 4); // LFE, associated data and coupling counts.
  put(0, 3);  // No mixdown fields; the declared maps exceed the remaining bits.
  av_packet_unref(damaged->native);
  CHECK_EQ(av_new_packet(damaged->native, int(bytes.size())), 0);
  std::copy(bytes.begin(), bytes.end(), damaged->native->data);
  damaged->view.payload = damaged->native->data;
  damaged->view.payload_size = bytes.size();
  auto upstream = at::decoder(input);
  CHECK_EQ(avcodec_send_packet(upstream->context, damaged->native), -1);
  CHECK_EQ(kirino::decode::status(-1), KIRINO_IO_ERROR);
  CHECK_EQ(kirino::decode::status(AVERROR(ENOMEM)), KIRINO_NO_MEMORY);
  CHECK_EQ(kirino::decode::status(AVERROR_EXTERNAL), KIRINO_IO_ERROR);
  CHECK_EQ(kirino::decode::status(AVERROR_BUG), KIRINO_IO_ERROR);
  CHECK_EQ(kirino::decode::status(AVERROR_BUG2), KIRINO_IO_ERROR);
  CHECK_EQ(kirino::decode::status(AVERROR(ENOSYS)), KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino::decode::status(AVERROR(ENOTSUP)), KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino::decode::status(AVERROR_PATCHWELCOME), KIRINO_UNSUPPORTED);
  auto decoder = at::decoder(input);
  at::Output output;
  for (size_t n = 0; n < input.packets.size(); ++n)
    at::send(decoder.get(), n == 10 ? damaged.get() : input.packets[n].get(), output);
  at::finish(decoder.get(), output);
  CHECK_EQ(output.errors, 1u);
  CHECK_EQ(output.samples, 48128u);
  CHECK_EQ(output.pts.size(), 47u);
  const auto &before = output.pts[9], &after = output.pts[10];
  CHECK_EQ(av_rescale_q(after.value, {1, after.timescale}, {1, 90000}) -
               av_rescale_q(before.value, {1, before.timescale}, {1, 90000}),
           3840);
}

void audio_format_and_epoch() {
  auto mono = at::input(path("mpeg2-mono")), stereo = at::input(path("avc-stereo"));
  auto decoder = at::decoder(mono);
  at::Output first;
  for (auto &p : mono.packets)
    at::send(decoder.get(), p.get(), first);
  CHECK(first.first);
  auto old_format = kirino_frame_view(first.first.get())->format_id;
  auto old_byte = kirino_frame_view(first.first.get())->planes[0].data[0];
  CHECK_EQ(kirino_decoder_send(decoder.get(), stereo.packets.front().get()), KIRINO_INVALID_DATA);
  at::Output second;
  for (auto &p : stereo.packets) {
    auto packet = at::clone(p.get());
    packet->view.track = mono.track.id;
    packet->view.service = mono.track.service;
    packet->view.observation = mono.track.observation;
    packet->view.configuration_revision = mono.track.configuration_revision;
    if (packet->view.pts.valid)
      packet->view.pts.value += packet->view.pts.timescale * 2;
    if (packet->view.dts.valid)
      packet->view.dts.value += packet->view.dts.timescale * 2;
    at::send(decoder.get(), packet.get(), second);
  }
  CHECK(second.first);
  CHECK_EQ(kirino_frame_view(second.first.get())->channels, 2);
  CHECK_GT(kirino_frame_view(second.first.get())->format_id, old_format);
  CHECK_EQ(kirino_frame_view(first.first.get())->channels, 1);
  kirino_decoder_reset(decoder.get(), 1);
  KirinoFrame *no_stale = nullptr;
  CHECK_EQ(kirino_decoder_receive(decoder.get(), &no_stale), KIRINO_AGAIN);
  CHECK_EQ(kirino_decoder_send(decoder.get(), mono.packets[0].get()), KIRINO_CANCELLED);
  at::Output current;
  for (auto &p : mono.packets) {
    auto packet = at::clone(p.get());
    packet->view.epoch = 1;
    packet->view.pts.epoch = 1;
    packet->view.dts.epoch = 1;
    packet->view.duration.epoch = 1;
    at::send(decoder.get(), packet.get(), current, 1);
  }
  at::finish(decoder.get(), current, 1);
  CHECK_GT(current.samples, 0);
  decoder.reset();
  CHECK_EQ(kirino_frame_view(first.first.get())->epoch, 0);
  CHECK_EQ(kirino_frame_view(first.first.get())->planes[0].data[0], old_byte);
}

void unknown_layout_and_colour() {
  KirinoFrame frame;
  frame.native = av_frame_alloc();
  CHECK(frame.native);
  frame.native->format = AV_SAMPLE_FMT_FLTP;
  frame.native->sample_rate = 48000;
  frame.native->nb_samples = 16;
  frame.native->ch_layout.order = AV_CHANNEL_ORDER_UNSPEC;
  frame.native->ch_layout.nb_channels = 6;
  CHECK_EQ(av_frame_get_buffer(frame.native, 0), 0);
  kirino::decode::describe_audio(frame, 1024 * 1024);
  CHECK_EQ(frame.view.channels, 6);
  CHECK_EQ(frame.view.audio_layout, KIRINO_LAYOUT_UNKNOWN);
  for (int n = 0; n < 6; ++n)
    CHECK_EQ(frame.view.channel_order[n], KIRINO_CHANNEL_UNKNOWN);
  KirinoFrame video;
  video.native = av_frame_alloc();
  video.native->format = AV_PIX_FMT_YUV420P;
  video.native->width = 64;
  video.native->height = 48;
  CHECK_EQ(av_frame_get_buffer(video.native, 0), 0);
  kirino::decode::describe_video(video, 1024 * 1024);
  CHECK_EQ(video.view.colour_range, KIRINO_RANGE_UNKNOWN);
  CHECK_EQ(video.view.colour_transfer, -1);
  CHECK_EQ(video.view.chroma_location, KIRINO_CHROMA_UNKNOWN);
  CHECK_EQ(video.view.sar_num, 0);
  video.native->color_trc = AVCOL_TRC_ARIB_STD_B67;
  bool rejected = false;
  try {
    kirino::decode::describe_video(video, 1024 * 1024);
  } catch (const kirino::decode::Error &e) {
    rejected = e.status == KIRINO_UNSUPPORTED;
  }
  CHECK(rejected);
}

// Registry path resolution stays local; broadcast bytes and metadata are not
// checked in.
void dual_mono_selection(const std::string &fixture_path) {
  auto input = at::input(fixture_path);
  std::array<at::Output, 3> output;
  for (size_t mode = 0; mode < 3; ++mode) {
    auto decoder = at::decoder(input, static_cast<KirinoAACSelection>(mode));
    for (auto &p : input.packets)
      at::send(decoder.get(), p.get(), output[mode]);
    at::finish(decoder.get(), output[mode]);
    CHECK_EQ(output[mode].errors, 0);
  }
  CHECK_EQ(output[0].hashes.size(), output[1].hashes.size());
  CHECK_EQ(output[0].hashes.size(), output[2].hashes.size());
  size_t selected = 0;
  for (size_t n = 0; n < output[0].hashes.size(); ++n) {
    auto both = output[0].hashes[n], main = output[1].hashes[n], sub = output[2].hashes[n];
    if (both == main && both == sub)
      continue;
    CHECK_EQ(main[0], both[0]);
    CHECK_EQ(main[1], both[0]);
    CHECK_EQ(sub[0], both[1]);
    CHECK_EQ(sub[1], both[1]);
    ++selected;
  }
  CHECK_GT(selected, 0);
  CHECK_EQ(output[1].samples, output[0].samples);
  CHECK_EQ(output[2].samples, output[0].samples);
}

void stale_token_epoch() {
  auto input = at::input(path("mpeg2-mono"));
  auto decoder = at::decoder(input);
  kirino_decoder_reset(decoder.get(), 1);
  KirinoFrame stale;
  stale.native = av_frame_alloc();
  CHECK(stale.native);
  auto old = std::make_unique<kirino::decode::PacketTime>(kirino::decode::PacketTime{
      {0, 90000, 0, true}, {0, 90000, 0, true}, {1024, 48000, 0, true}, 0, {}});
  stale.native->opaque_ref = av_buffer_create(
      reinterpret_cast<uint8_t *>(old.get()), sizeof(kirino::decode::PacketTime),
      [](void *, uint8_t *data) { delete reinterpret_cast<kirino::decode::PacketTime *>(data); },
      nullptr, 0);
  CHECK(stale.native->opaque_ref);
  old.release();
  stale.view.kind = KIRINO_MEDIA_AUDIO;
  stale.view.sample_count = 1024;
  stale.view.sample_rate = 48000;
  bool rejected = false;
  try {
    decoder->timing(stale);
  } catch (const kirino::decode::Error &e) {
    rejected = e.status == KIRINO_CANCELLED;
  }
  CHECK(rejected);
}

void unknown_time_after_damage() {
  auto input = at::input(path("mpeg2-mono"));
  auto decoder = at::decoder(input);
  at::Output known;
  at::send(decoder.get(), input.packets[0].get(), known);
  CHECK(known.first);
  auto damaged = at::clone(input.packets[10].get());
  CHECK_EQ(av_packet_make_writable(damaged->native), 0);
  std::fill_n(damaged->native->data, damaged->native->size, 0xff);
  damaged->view.payload = damaged->native->data;
  CHECK_EQ(kirino_decoder_send(decoder.get(), damaged.get()), KIRINO_INVALID_DATA);
  auto missing = at::clone(input.packets[11].get());
  missing->view.pts.valid = false;
  missing->view.dts.valid = false;
  CHECK_EQ(kirino_decoder_send(decoder.get(), missing.get()), KIRINO_OK);
  KirinoFrame *raw = nullptr;
  CHECK_EQ(kirino_decoder_receive(decoder.get(), &raw), KIRINO_OK);
  at::Frame frame(raw, kirino_frame_release);
  CHECK(!kirino_frame_view(raw)->pts.valid);
  CHECK(!kirino_frame_view(raw)->source_pts.valid);
}
