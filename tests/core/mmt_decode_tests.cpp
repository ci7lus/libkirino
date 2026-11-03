// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include <cstdio>
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <kirino/input.h>
#include <map>
#include <memory>
#include <string>

namespace {
std::string path(const char *name) {
  return std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name;
}

struct File {
  FILE *f = nullptr;
  uint64_t size = 0;

  explicit File(const std::string &name) : f(std::fopen(name.c_str(), "rb")) {
    CHECK(f);
    fseeko(f, 0, SEEK_END);
    size = uint64_t(ftello(f));
    fseeko(f, 0, SEEK_SET);
  }

  ~File() { std::fclose(f); }

  KirinoSource source() {
    return {
        this,
        [](void *c) { return KirinoSourceInfo{true, true, true, static_cast<File *>(c)->size}; },
        [](void *c, uint8_t *out, size_t n) {
          auto &s = *static_cast<File *>(c);
          const auto offset = uint64_t(ftello(s.f));
          const auto got = std::fread(out, 1, n, s.f);
          return got ? KirinoReadResult{KIRINO_OK, got, offset}
                     : KirinoReadResult{std::feof(s.f) ? KIRINO_END : KIRINO_IO_ERROR, 0, offset};
        },
        [](void *c, int64_t offset, KirinoSeekWhence whence) {
          auto &s = *static_cast<File *>(c);
          const int origin = whence == KIRINO_SEEK_SET   ? SEEK_SET
                             : whence == KIRINO_SEEK_CUR ? SEEK_CUR
                                                         : SEEK_END;
          return fseeko(s.f, offset, origin) ? KirinoSeekResult{KIRINO_IO_ERROR, 0}
                                             : KirinoSeekResult{KIRINO_OK, int64_t(ftello(s.f))};
        },
        [](void *) {},
        [](void *) {},
        [](void *) {}};
  }
};

using Packet = std::unique_ptr<KirinoPacket, decltype(&kirino_packet_release)>;
using Frame = std::unique_ptr<KirinoFrame, decltype(&kirino_frame_release)>;
using Decoder = std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>;

struct Track {
  KirinoTrackView view{};
  Decoder decoder{nullptr, kirino_decoder_destroy};
  uint64_t sent = 0, frames = 0, invalid = 0, epoch = 0, epochs = 0, refusals = 0;
  std::map<int, uint64_t> channels;
  std::map<KirinoStatus, uint64_t> refused;
  KirinoFrameView first{};
};

// Drains one recording through the product MMT demux and public decoders.
// stop(tracks) ends the walk early once the case has what it asserts.
template <class Stop>
std::map<uint64_t, Track> decode(const char *name, uint64_t probe_bytes, uint64_t video_limit,
                                 Stop stop) {
  File file(path(name));
  auto source = file.source();
  KirinoInputConfig input_config{};
  // The first MMT context can sit hundreds of KiB to MiB into a recording.
  input_config.wait_for_mmt_context = true;
  input_config.max_probe_bytes = input_config.max_retained_bytes = probe_bytes;
  input_config.max_probe_milliseconds = 600000; // Sanitizer builds parse slowly.
  input_config.max_probe_reads = 1u << 20;
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &input_config, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                            kirino_input_release);
  if (const auto probed = kirino_input_probe(input); probed != KIRINO_OK) {
    KirinoInputInfo info{};
    kirino_input_info(input, &info);
    std::cerr << "probe " << probed << " end=" << int(info.end_reason)
              << " bytes=" << info.observed_bytes << " reads=" << info.read_count << '\n';
    CHECK_EQ(probed, KIRINO_OK);
  }
  KirinoDemuxConfig config{};
  config.input = input;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  {
    // The rich catalog reports what the worker may select before any frame.
    KirinoMediaCatalog *rich = nullptr;
    CHECK_EQ(kirino_demux_media_catalog(raw, &rich), KIRINO_OK);
    std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> owner(
        rich, kirino_media_catalog_release);
    const auto &v = *kirino_media_catalog_view(rich);
    bool video = false, main_audio = false;
    for (size_t n = 0; n < v.track_count; ++n) {
      const auto &t = v.tracks[n];
      CHECK_EQ(t.demux.state, KIRINO_CAPABILITY_AVAILABLE);
      if (t.codec == KIRINO_CODEC_HEVC) {
        video = true;
        CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_PENDING);
      }
      if (t.codec == KIRINO_CODEC_AAC_LATM && t.audio.main_component) {
        main_audio = true;
        CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_PENDING);
        CHECK(t.audio.channels == 2 || t.audio.channels == 6);
      }
      if (t.codec == KIRINO_CODEC_B62)
        CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_UNSUPPORTED);
    }
    CHECK(video && main_audio);
  }
  std::map<uint64_t, Track> tracks;
  const auto receive = [](Track &t) {
    for (;;) {
      KirinoFrame *out = nullptr;
      const auto status = kirino_decoder_receive(t.decoder.get(), &out);
      if (status == KIRINO_AGAIN || status == KIRINO_END)
        return;
      if (status != KIRINO_OK) {
        ++t.refused[status];
        ++t.refusals;
        continue;
      }
      Frame frame(out, kirino_frame_release);
      const auto &v = *kirino_frame_view(frame.get());
      if (!t.frames++)
        t.first = v;
      if (v.kind == KIRINO_MEDIA_AUDIO)
        ++t.channels[v.channels];
    }
  };
  for (;;) {
    KirinoPacket *next = nullptr;
    const auto status = kirino_demux_next(raw, &next);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(next, kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    if (p.codec != KIRINO_CODEC_HEVC && p.codec != KIRINO_CODEC_AAC_LATM)
      continue;
    auto &t = tracks[p.track.value];
    if (p.codec == KIRINO_CODEC_HEVC && t.frames >= video_limit)
      continue;
    if (!t.decoder || t.view.configuration_revision != p.configuration_revision) {
      KirinoCatalog *catalog = nullptr;
      CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
      std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> owner(
          catalog, kirino_catalog_release);
      const auto &c = *kirino_catalog_view(catalog);
      const KirinoTrackView *view = nullptr;
      for (size_t n = 0; n < c.track_count; ++n)
        if (c.tracks[n].id.value == p.track.value)
          view = &c.tracks[n];
      CHECK(view);
      CHECK_EQ(view->configuration_revision, p.configuration_revision);
      t.view = *view;
      KirinoDecodeConfig decode{};
      decode.epoch = p.epoch;
      decode.video_path = KIRINO_DECODE_SOFTWARE;
      KirinoDecoder *created = nullptr;
      CHECK_EQ(kirino_decoder_create(&t.view, &decode, &created, nullptr), KIRINO_OK);
      t.decoder.reset(created);
    }
    if (t.epoch != p.epoch) {
      if (t.epoch)
        std::cerr << "epoch track=" << p.track.value << " " << t.epoch << "->" << p.epoch
                  << " at sent=" << t.sent << " discontinuity=" << p.discontinuity
                  << " rap=" << p.random_access << '\n';
      kirino_decoder_reset(t.decoder.get(), p.epoch);
      t.epoch = p.epoch;
      ++t.epochs;
    }
    const auto sent = kirino_decoder_send(t.decoder.get(), next);
    if (sent == KIRINO_INVALID_DATA)
      ++t.invalid;
    else if (sent != KIRINO_OK) {
      std::cerr << "send codec=" << int(p.codec) << " status=" << sent << " sent=" << t.sent
                << " failure=" << kirino_decoder_failure(t.decoder.get()).reason << '\n';
      CHECK_EQ(sent, KIRINO_OK);
    }
    ++t.sent;
    receive(t);
    if (stop(tracks))
      return tracks;
  }
  for (auto &[id, t] : tracks) {
    if (kirino_decoder_drain(t.decoder.get()) == KIRINO_OK)
      receive(t);
  }
  return tracks;
}

uint64_t audio_frames(const std::map<uint64_t, Track> &tracks) {
  uint64_t n = 0;
  for (const auto &[id, t] : tracks)
    if (t.view.kind == KIRINO_MEDIA_AUDIO)
      n += t.frames;
  return n;
}

uint64_t video_frames(const std::map<uint64_t, Track> &tracks) {
  uint64_t n = 0;
  for (const auto &[id, t] : tracks)
    if (t.view.kind == KIRINO_MEDIA_VIDEO)
      n += t.frames;
  return n;
}

void bs4k_hevc_main10_and_stereo_latm() {
  const auto tracks = decode("bs4k-hlg.mmts", 2u << 20, 8, [](const auto &t) {
    return video_frames(t) >= 8 && audio_frames(t) >= 200;
  });
  bool video = false, audio = false;
  for (const auto &[id, t] : tracks) {
    if (t.view.kind == KIRINO_MEDIA_VIDEO) {
      video = true;
      CHECK_EQ(t.view.codec, KIRINO_CODEC_HEVC);
      CHECK_GT(t.frames, 7u);
      CHECK_EQ(t.invalid, 0u);
      CHECK(t.refused.empty());
      CHECK_EQ(t.first.width, 3840);
      CHECK_EQ(t.first.height, 2160);
      CHECK_EQ(t.first.bit_depth, 10);
      CHECK_EQ(t.first.colour_transfer, 18); // ARIB STD-B67 (HLG).
      CHECK_EQ(t.first.field_order, KIRINO_FIELD_PROGRESSIVE);
    } else {
      audio = true;
      CHECK_EQ(t.view.codec, KIRINO_CODEC_AAC_LATM);
      CHECK_GT(t.frames, 199u);
      CHECK_EQ(t.invalid, 0u);
      CHECK(t.refused.empty());
      CHECK_EQ(t.first.sample_rate, 48000);
      CHECK_EQ(t.first.sample_count, 1024);
      CHECK_EQ(t.first.channels, 2);
      CHECK_EQ(t.first.audio_layout, KIRINO_LAYOUT_STEREO);
      CHECK(t.first.pts.valid);
    }
  }
  CHECK(video && audio);
}

// Every LATM access unit yields a frame or, for 22.2 sections until the
// 24-channel frame description exists, an UNSUPPORTED refusal.
void bs8k_multichannel_latm() {
  const auto tracks =
      decode("bs8k-multichannel.mmts", 16u << 20, 1, [](const auto &) { return false; });
  size_t audio = 0, video = 0;
  bool five_one = false, stereo = false;
  for (const auto &[id, t] : tracks) {
    if (t.view.kind != KIRINO_MEDIA_AUDIO)
      continue;
    ++audio;
    CHECK_EQ(t.invalid, 0u);
    CHECK_GT(t.frames, 0u);
    CHECK_GT(t.epochs, 0u);
    CHECK_EQ(t.frames + t.refusals, t.sent);
    five_one |= t.channels.count(6) > 0;
    stereo |= t.channels.count(2) > 0;
    for (const auto &[status, count] : t.refused)
      CHECK_EQ(status, KIRINO_UNSUPPORTED);
    std::cerr << "8K audio track frames=" << t.frames
              << " refused=" << (t.refused.empty() ? 0 : t.refused.begin()->second) << '\n';
  }
  CHECK_EQ(audio, 3u);
  CHECK(five_one && stereo);
  for (const auto &[id, t] : tracks)
    if (t.view.kind == KIRINO_MEDIA_VIDEO) {
      ++video;
      CHECK_EQ(t.invalid, 0u);
      CHECK_GT(t.frames, 0u);
      CHECK_EQ(t.first.width, 7680);
      CHECK_EQ(t.first.height, 4320);
      CHECK_EQ(t.first.bit_depth, 10);
    }
  CHECK_EQ(video, 1u);
}

// Runs split each track at configuration and epoch changes; every run ends
// once, no packet uses an ended run, and EOF ends the open runs.
void bs8k_runs_follow_configuration_and_epoch() {
  File file(path("bs8k-multichannel.mmts"));
  auto source = file.source();
  KirinoInputConfig input_config{};
  input_config.wait_for_mmt_context = true;
  input_config.max_probe_bytes = input_config.max_retained_bytes = 16u << 20;
  input_config.max_probe_milliseconds = 600000;
  input_config.max_probe_reads = 1u << 20;
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &input_config, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                            kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  KirinoDemuxConfig config{};
  config.input = input;
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  std::map<uint64_t, uint64_t> current; // track -> open run
  std::map<uint64_t, KirinoDemuxRunEndReason> ended;
  uint64_t runs = 0, successors = 0;
  const auto poll = [&] {
    KirinoDemuxRunEnd end{};
    while (kirino_demux_poll_run_end(raw, &end) == KIRINO_OK) {
      CHECK(!ended.count(end.run_id));
      ended[end.run_id] = end.reason;
      successors += end.reason == KIRINO_RUN_END_SUCCESSOR;
    }
  };
  for (;;) {
    KirinoPacket *next = nullptr;
    const auto status = kirino_demux_next(raw, &next);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(next, kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    const auto *run = kirino_packet_run(next);
    CHECK(run);
    CHECK_EQ(run->track.id.value, p.track.value);
    CHECK_EQ(run->track.configuration_revision, p.configuration_revision);
    CHECK_EQ(run->epoch, p.epoch);
    CHECK(p.has_input_range && p.physical_offset == int64_t(p.input_begin));
    CHECK(!ended.count(run->run_id));
    auto &open = current[p.track.value];
    if (open != run->run_id) {
      CHECK(open < run->run_id);
      open = run->run_id;
      ++runs;
    }
    poll();
  }
  poll();
  CHECK_EQ(ended.size(), runs);
  CHECK_GT(successors, 0u);
  for (const auto &[track, id] : current)
    CHECK_EQ(ended.at(id), KIRINO_RUN_END_SOURCE_END);
  std::cerr << "8K runs=" << runs << " successor ends=" << successors << '\n';
}
} // namespace

int main() {
  try {
    bs4k_hevc_main10_and_stereo_latm();
    bs8k_multichannel_latm();
    bs8k_runs_follow_configuration_and_epoch();
    std::cout << "PASS MMT HEVC/LATM decode from supplied BS4K/BS8K recordings\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
