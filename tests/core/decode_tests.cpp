// SPDX-License-Identifier: MPL-2.0
#include "ts_fixture.hpp"
#include <functional>
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <map>
#include <memory>
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;
using Catalog = std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)>;
using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;

struct Result {
  size_t video = 0, samples = 0;
  int channels = 0;
  KirinoAudioLayout layout = KIRINO_LAYOUT_UNKNOWN;
  bool hardware = false;
  std::vector<Frame> retained;
  std::vector<std::array<uint64_t, 2>> hashes;
};

static fixture::Bytes load(const std::string &name) {
  std::ifstream f(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name + ".ts",
                  std::ios::binary);
  CHECK(f.good());
  return {std::istreambuf_iterator<char>(f), {}};
}

static void receive(KirinoDecoder *d, Result &result) {
  for (;;) {
    KirinoFrame *raw = nullptr;
    auto status = kirino_decoder_receive(d, &raw);
    if (status == KIRINO_AGAIN || status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    CHECK(raw);
    Frame frame(raw, kirino_frame_release);
    auto *v = kirino_frame_view(raw);
    CHECK(v);
    CHECK(v->pts.valid);
    CHECK(v->duration.valid);
    CHECK(v->source_pts.valid);
    CHECK_EQ(v->source_pts.epoch, v->epoch);
    CHECK_GT(v->duration.value, 0);
    CHECK_GT(v->format_id, 0);
    CHECK_EQ(v->epoch, 0);
    if (v->kind == KIRINO_MEDIA_VIDEO) {
      ++result.video;
      result.hardware |= v->hardware;
      CHECK_EQ(v->width, 320);
      CHECK_EQ(v->height, 240);
      if (v->hardware) {
        CHECK_EQ(v->plane_count, 0);
        CHECK_EQ(v->pixel_format, KIRINO_PIXEL_HARDWARE);
      } else {
        CHECK_GT(v->plane_count, 0);
        CHECK(v->planes[0].data);
        CHECK_GT(v->planes[0].size, 0);
      }
    } else {
      result.samples += v->sample_count;
      result.channels = v->channels;
      result.layout = v->audio_layout;
      CHECK_EQ(v->sample_rate, 48000);
      CHECK_EQ(v->sample_format, KIRINO_SAMPLE_F32);
      CHECK(v->planar);
      CHECK_EQ(v->plane_count, size_t(v->channels));
    }
    if (std::none_of(result.retained.begin(), result.retained.end(), [&](const Frame &held) {
          return kirino_frame_view(held.get())->kind == v->kind;
        }))
      result.retained.push_back(std::move(frame));
  }
}

static Result decode(fixture::Bytes input, KirinoDecodeConfig config = {}) {
  fixture::MemorySource memory(std::move(input));
  auto source = memory.source();
  KirinoDemux *raw_demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw_demux), KIRINO_OK);
  Demux demux(raw_demux, kirino_demux_destroy);
  KirinoCatalog *raw_catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw_demux, &raw_catalog), KIRINO_OK);
  Catalog catalog(raw_catalog, kirino_catalog_release);
  auto *view = kirino_catalog_view(raw_catalog);
  std::map<int32_t, Decoder> decoders;
  for (size_t n = 0; n < view->track_count; ++n) {
    const auto &track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_VIDEO && track.kind != KIRINO_MEDIA_AUDIO)
      continue;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&track, &config, &decoder), KIRINO_OK);
    CHECK(decoder);
    decoders.emplace(track.track_id, Decoder(decoder, kirino_decoder_destroy));
  }
  Result result;
  for (;;) {
    KirinoPacket *raw = nullptr;
    auto status = kirino_demux_next(raw_demux, &raw);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(raw, kirino_packet_release);
    auto found = decoders.find(kirino_packet_view(raw)->track_id);
    if (found == decoders.end())
      continue;
    for (;;) {
      status = kirino_decoder_send(found->second.get(), raw);
      if (status != KIRINO_AGAIN)
        break;
      receive(found->second.get(), result);
    }
    CHECK_EQ(status, KIRINO_OK);
    packet.reset();
    receive(found->second.get(), result);
  }
  for (auto &[id, d] : decoders) {
    (void)id;
    auto status = kirino_decoder_drain(d.get());
    while (status == KIRINO_AGAIN) {
      receive(d.get(), result);
      status = kirino_decoder_drain(d.get());
    }
    CHECK(status == KIRINO_OK || status == KIRINO_END);
    receive(d.get(), result);
    KirinoFrame *f = nullptr;
    CHECK_EQ(kirino_decoder_receive(d.get(), &f), KIRINO_END);
  }
  decoders.clear();
  catalog.reset();
  demux.reset();
  for (auto &frame : result.retained) {
    auto *v = kirino_frame_view(frame.get());
    if (!v->hardware && v->plane_count) {
      volatile auto byte = v->planes[0].data[0];
      (void)byte;
    }
  }
  return result;
}

void audio_gap_and_damage();
void truncated_pce_recovers_audio();
void audio_format_and_epoch();
void unknown_layout_and_colour();
void dual_mono_selection(const std::string &);
void stale_token_epoch();
void unknown_time_after_damage();

static void finite_decode() {
  auto m = decode(load("mpeg2-mono"));
  CHECK_EQ(m.video, 30);
  CHECK_EQ(m.samples, 49152);
  CHECK_EQ(m.channels, 1);
  CHECK_EQ(m.layout, KIRINO_LAYOUT_MONO);
  auto s = decode(load("avc-stereo"));
  CHECK_EQ(s.video, 25);
  CHECK_EQ(s.samples, 49152);
  CHECK_EQ(s.layout, KIRINO_LAYOUT_STEREO);
  auto surround = decode(load("mpeg2-surround"));
  CHECK_EQ(surround.channels, 6);
  CHECK(surround.layout == KIRINO_LAYOUT_5_1_BACK || surround.layout == KIRINO_LAYOUT_5_1_SIDE);
}

static void explicit_hardware() {
  KirinoDecodeConfig config{};
  config.video_path = KIRINO_DECODE_REQUIRE_HARDWARE;
  auto hw = decode(load("avc-stereo"), config);
  CHECK(hw.hardware);
  CHECK_EQ(hw.video, 25);
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  int failed = 0;
  for (const auto &[name, test] : std::vector<std::pair<const char *, std::function<void()>>>{
           {"finite_decode", finite_decode},
           {"explicit_hardware", explicit_hardware},
           {"audio_gap_and_damage", audio_gap_and_damage},
           {"truncated_pce_recovers_audio", truncated_pce_recovers_audio},
           {"audio_format_and_epoch", audio_format_and_epoch},
           {"unknown_layout_and_colour", unknown_layout_and_colour},
           {"stale_token_epoch", stale_token_epoch},
           {"unknown_time_after_damage", unknown_time_after_damage},
           {"dual_mono_selection", [&] { dual_mono_selection(argv[1]); }}}) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception &e) {
      ++failed;
      std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
  }
  return failed ? 1 : 0;
}
