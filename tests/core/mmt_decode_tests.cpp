// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "demux/demux_internal.hpp"
#include "mmt_live_fixture.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <kirino/analysis.h>
#include <kirino/caption.h>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <kirino/input.h>
#include <kirino/recording.h>
#include <kirino/timing.h>
#include <map>
#include <memory>
#include <set>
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
  KirinoMediaKind kind = KIRINO_MEDIA_UNKNOWN;
  KirinoCodec codec = KIRINO_CODEC_UNKNOWN;
  uint64_t configuration_revision = 0;
  Decoder decoder{nullptr, kirino_decoder_destroy};
  uint64_t sent = 0, frames = 0, invalid = 0, epoch = 0, epochs = 0, refusals = 0;
  std::map<int, uint64_t> channels;
  std::map<KirinoStatus, uint64_t> refused;
  KirinoFrameView first{};
  // Downmix state: signalled frames per channel count and revision changes
  // that a PCM format change does not explain.
  std::map<int, uint64_t> signalled_mix;
  uint64_t mix_revision = 0, mix_format = 0, coefficient_only_changes = 0;
};

// Drains one recording through the product MMT demux and public decoders.
// stop(tracks) ends the walk early once the case has what it asserts.
template <class Stop>
std::map<uint64_t, Track> decode(const char *name, uint64_t probe_bytes, uint64_t video_limit,
                                 Stop stop, bool require_main_audio = true) {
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
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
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
        CHECK_EQ(t.decode.state, KIRINO_CAPABILITY_PENDING);
    }
    CHECK(video && (main_audio || !require_main_audio));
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
      if (v.kind == KIRINO_MEDIA_AUDIO) {
        ++t.channels[v.channels];
        KirinoAudioMix mix{};
        CHECK_EQ(kirino_frame_audio_mix(frame.get(), &mix), KIRINO_OK);
        CHECK_GT(mix.revision, 0u);
        if (t.mix_revision && mix.revision != t.mix_revision && v.format_id == t.mix_format)
          ++t.coefficient_only_changes;
        t.mix_revision = mix.revision;
        t.mix_format = v.format_id;
        if (v.channels == 24 && mix.surround_origin == KIRINO_MIX_SIGNALLED) {
          // The recording signals the B32 6.2.3(3)(d) default indices.
          static constexpr uint8_t defaults[6] = {3, 3, 0, 4, 2, 7};
          CHECK(std::equal(defaults, defaults + 6, mix.surround_index));
          CHECK(!mix.surround_unapplied);
          ++t.signalled_mix[24];
        }
        if (v.channels == 6 && mix.stereo_origin == KIRINO_MIX_SIGNALLED) {
          // In-block PCE matrix_mixdown_idx 0: k = 1/sqrt(2).
          CHECK(std::abs(mix.stereo_surround - float(M_SQRT1_2)) < 1e-6f);
          ++t.signalled_mix[6];
        }
        if (v.channels <= 2)
          CHECK_EQ(mix.stereo_origin, KIRINO_MIX_DEFAULT);
        if (v.channels != 24)
          CHECK_EQ(mix.surround_origin, KIRINO_MIX_DEFAULT);
      }
      if (v.kind == KIRINO_MEDIA_AUDIO && v.channels == 24) {
        CHECK_EQ(v.audio_layout, KIRINO_LAYOUT_22_2);
        CHECK_EQ(v.plane_count, 24u);
        // FFmpeg's native 22.2 order, which the CoreAudio labelling relies on.
        static constexpr KirinoAudioChannel order[24] = {KIRINO_CHANNEL_FRONT_LEFT,
                                                         KIRINO_CHANNEL_FRONT_RIGHT,
                                                         KIRINO_CHANNEL_FRONT_CENTER,
                                                         KIRINO_CHANNEL_LFE,
                                                         KIRINO_CHANNEL_BACK_LEFT,
                                                         KIRINO_CHANNEL_BACK_RIGHT,
                                                         KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER,
                                                         KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER,
                                                         KIRINO_CHANNEL_BACK_CENTER,
                                                         KIRINO_CHANNEL_SIDE_LEFT,
                                                         KIRINO_CHANNEL_SIDE_RIGHT,
                                                         KIRINO_CHANNEL_TOP_CENTER,
                                                         KIRINO_CHANNEL_TOP_FRONT_LEFT,
                                                         KIRINO_CHANNEL_TOP_FRONT_CENTER,
                                                         KIRINO_CHANNEL_TOP_FRONT_RIGHT,
                                                         KIRINO_CHANNEL_TOP_BACK_LEFT,
                                                         KIRINO_CHANNEL_TOP_BACK_CENTER,
                                                         KIRINO_CHANNEL_TOP_BACK_RIGHT,
                                                         KIRINO_CHANNEL_LFE2,
                                                         KIRINO_CHANNEL_TOP_SIDE_LEFT,
                                                         KIRINO_CHANNEL_TOP_SIDE_RIGHT,
                                                         KIRINO_CHANNEL_BOTTOM_FRONT_CENTER,
                                                         KIRINO_CHANNEL_BOTTOM_FRONT_LEFT,
                                                         KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT};
        CHECK(std::equal(order, order + 24, v.channel_order));
      }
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
    if (!t.decoder || t.configuration_revision != p.configuration_revision) {
      const auto *run = kirino_packet_run(next);
      CHECK(run);
      CHECK_EQ(run->track.configuration_revision, p.configuration_revision);
      KirinoDecodeConfig decode{};
      decode.epoch = run->epoch;
      decode.video_path = KIRINO_DECODE_SOFTWARE;
      KirinoDecoder *created = nullptr;
      CHECK_EQ(kirino_decoder_create(&run->track, &decode, &created, nullptr), KIRINO_OK);
      t.decoder.reset(created);
      t.configuration_revision = run->track.configuration_revision;
      t.kind = run->track.kind;
      t.codec = run->track.codec;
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
    if (t.kind == KIRINO_MEDIA_AUDIO)
      n += t.frames;
  return n;
}

uint64_t video_frames(const std::map<uint64_t, Track> &tracks) {
  uint64_t n = 0;
  for (const auto &[id, t] : tracks)
    if (t.kind == KIRINO_MEDIA_VIDEO)
      n += t.frames;
  return n;
}

void bs4k_hevc_main10_and_stereo_latm() {
  const auto tracks = decode("bs4k-hlg.mmts", 2u << 20, 8, [](const auto &t) {
    return video_frames(t) >= 8 && audio_frames(t) >= 200;
  });
  bool video = false, audio = false;
  for (const auto &[id, t] : tracks) {
    if (t.kind == KIRINO_MEDIA_VIDEO) {
      video = true;
      CHECK_EQ(t.codec, KIRINO_CODEC_HEVC);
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
      CHECK_EQ(t.codec, KIRINO_CODEC_AAC_LATM);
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

// Every LATM access unit, including the 22.2 section, yields a labelled frame.
void bs8k_multichannel_latm() {
  const auto tracks =
      decode("bs8k-multichannel.mmts", 16u << 20, 1, [](const auto &) { return false; });
  size_t audio = 0, video = 0;
  bool five_one = false, stereo = false, arib = false;
  for (const auto &[id, t] : tracks) {
    if (t.kind != KIRINO_MEDIA_AUDIO)
      continue;
    ++audio;
    CHECK_EQ(t.invalid, 0u);
    CHECK_GT(t.frames, 0u);
    CHECK_GT(t.epochs, 0u);
    CHECK_EQ(t.frames + t.refusals, t.sent);
    five_one |= t.channels.count(6) > 0;
    arib |= t.channels.count(24) > 0;
    stereo |= t.channels.count(2) > 0;
    CHECK(t.refused.empty());
    // Every 22.2 and 5.1 block carries its mix; nothing changes within a format.
    const auto at = [](const std::map<int, uint64_t> &m, int k) {
      const auto i = m.find(k);
      return i == m.end() ? uint64_t(0) : i->second;
    };
    CHECK_EQ(at(t.signalled_mix, 24), at(t.channels, 24));
    CHECK_EQ(at(t.signalled_mix, 6), at(t.channels, 6));
    CHECK_EQ(t.coefficient_only_changes, 0u);
    std::cerr << "8K audio track frames=" << t.frames
              << " refused=" << (t.refused.empty() ? 0 : t.refused.begin()->second) << '\n';
  }
  CHECK_EQ(audio, 3u);
  CHECK(five_one && stereo && arib);
  for (const auto &[id, t] : tracks)
    if (t.kind == KIRINO_MEDIA_VIDEO) {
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
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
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

// The recording's B62 documents decode as type0 TTML into a caption store;
// each selected document has text and renders to a caption image.
void bs8k_b62_documents_select_and_render() {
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
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  std::unique_ptr<KirinoCaption, decltype(&kirino_caption_destroy)> store(nullptr,
                                                                          kirino_caption_destroy);
  KirinoCaptionRenderConfig render{};
  KirinoCaptionRenderer *renderer = nullptr;
  CHECK_EQ(kirino_caption_renderer_create(&render, &renderer), KIRINO_OK);
  std::unique_ptr<KirinoCaptionRenderer, decltype(&kirino_caption_renderer_destroy)> renderer_owner(
      renderer, kirino_caption_renderer_destroy);
  size_t documents = 0, rendered = 0;
  uint64_t epoch = 0;
  KirinoTime previous_end{};
  for (;;) {
    KirinoPacket *next = nullptr;
    const auto status = kirino_demux_next(raw, &next);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(next, kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    if (p.codec != KIRINO_CODEC_B62)
      continue;
    if (!store) {
      KirinoCaptionConfig c{};
      c.epoch = p.epoch;
      c.source = p.track.source;
      c.observation = p.observation;
      c.component = p.track;
      c.plane = KIRINO_CAPTION_PLANE_CAPTION;
      c.format = KIRINO_CAPTION_FORMAT_B62;
      KirinoCaption *created = nullptr;
      CHECK_EQ(kirino_caption_create(&c, &created), KIRINO_OK);
      store.reset(created);
    }
    if (epoch != p.epoch) {
      kirino_caption_reset(store.get(), p.epoch);
      epoch = p.epoch;
      previous_end = {};
    }
    CHECK_EQ(kirino_caption_feed_at(store.get(), next, nullptr), KIRINO_OK);
    KirinoCaptionSelection selection{};
    KirinoCaptionContentCursor cursor{}, again{};
    const KirinoTime arrival{p.pts.value * 1000 / p.pts.timescale, 1000, p.epoch, true};
    CHECK_EQ(kirino_caption_content_cursor(store.get(), &selection, arrival, &cursor), KIRINO_OK);
    CHECK(cursor.next_change.valid);
    // A document starts shortly after the packet that carries it.
    CHECK(cursor.next_change.value >= arrival.value &&
          cursor.next_change.value - arrival.value < 1000);
    if (previous_end.valid)
      CHECK_EQ(cursor.next_change.value, previous_end.value);
    // Re-sending the same document publishes nothing new.
    CHECK_EQ(kirino_caption_feed_at(store.get(), next, nullptr), KIRINO_OK);
    CHECK_EQ(kirino_caption_content_cursor(store.get(), &selection, arrival, &again), KIRINO_OK);
    CHECK_EQ(again.revision, cursor.revision);
    CHECK_EQ(kirino_caption_advance(store.get(), cursor.next_change), KIRINO_OK);
    KirinoCaptionSnapshot *snapshot = nullptr;
    CHECK_EQ(kirino_caption_select(store.get(), &selection, cursor.next_change, &snapshot),
             KIRINO_OK);
    std::unique_ptr<KirinoCaptionSnapshot, decltype(&kirino_caption_snapshot_release)> owned(
        snapshot, kirino_caption_snapshot_release);
    const auto &v = *kirino_caption_snapshot_view(snapshot);
    CHECK_EQ(v.state, KIRINO_CAPTION_AVAILABLE);
    CHECK_GT(v.text_size, 0u);
    CHECK(v.text_complete);
    CHECK(v.end.valid && v.end.value > v.start.value);
    previous_end = v.end;
    ++documents;
    KirinoCaptionRenderRequest request{1920, 1080, 0, 0, 0, 0, 1, 1};
    KirinoCaptionImage *image = nullptr;
    CHECK_EQ(kirino_caption_snapshot_render(renderer, snapshot, &request, &image), KIRINO_OK);
    rendered += kirino_caption_image_view(image)->region_count > 0;
    kirino_caption_image_release(image);
  }
  CHECK_EQ(documents, 2u);
  CHECK_EQ(rendered, 2u);
}

// A byte seek into the middle of the recording reacquires signalling and
// continues with later media under a new acquisition that decodes again.
void bs4k_byte_seek_reacquires_and_decodes() {
  File file(path("bs4k-hlg.mmts"));
  auto source = file.source();
  KirinoInputConfig input_config{};
  input_config.wait_for_mmt_context = true;
  input_config.max_probe_bytes = input_config.max_retained_bytes = 2u << 20;
  input_config.max_probe_milliseconds = 600000;
  input_config.max_probe_reads = 1u << 20;
  KirinoInput *input = nullptr;
  CHECK_EQ(kirino_input_create(&source, &input_config, &input), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(input,
                                                                            kirino_input_release);
  CHECK_EQ(kirino_input_probe(input), KIRINO_OK);
  KirinoDemuxConfig config{};
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  KirinoPacket *next = nullptr;
  CHECK_EQ(kirino_demux_next(raw, &next), KIRINO_OK);
  Packet before(next, kirino_packet_release);
  const auto before_view = *kirino_packet_view(next);
  const auto before_run = kirino_packet_run(next)->run_id;
  KirinoByteSeekResult result{};
  CHECK_EQ(kirino_demux_seek_byte(raw, file.size / 2, &result), KIRINO_OK);
  CHECK_EQ(result.requested_offset, file.size / 2);
  CHECK(result.seek_offset <= result.requested_offset);
  CHECK(result.first_packet_time.valid);
  // The timeline continues across the new acquisition: the middle of a
  // recording several minutes long is well past one minute.
  CHECK(result.first_packet_time.value / result.first_packet_time.timescale >
        before_view.pts.value / before_view.pts.timescale + 60);
  KirinoDemuxRunEnd end{};
  bool invalidated = false;
  while (kirino_demux_poll_run_end(raw, &end) == KIRINO_OK)
    invalidated |= end.run_id == before_run && end.reason == KIRINO_RUN_END_SEEK_INVALIDATION;
  CHECK(invalidated);
  std::map<uint64_t, Decoder> decoders;
  std::map<KirinoMediaKind, uint64_t> frames;
  for (int n = 0; n < 2000 && (frames[KIRINO_MEDIA_VIDEO] < 2 || frames[KIRINO_MEDIA_AUDIO] < 20);
       ++n) {
    CHECK_EQ(kirino_demux_next(raw, &next), KIRINO_OK);
    Packet packet(next, kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    CHECK(p.observation.acquisition_epoch > before_view.observation.acquisition_epoch);
    if (p.codec != KIRINO_CODEC_HEVC && p.codec != KIRINO_CODEC_AAC_LATM)
      continue;
    CHECK(p.physical_offset >= int64_t(result.seek_offset));
    const auto &run = *kirino_packet_run(next);
    auto &decoder = decoders.try_emplace(run.run_id, nullptr, kirino_decoder_destroy).first->second;
    if (!decoder) {
      KirinoDecodeConfig decode{};
      decode.epoch = run.epoch;
      decode.video_path = KIRINO_DECODE_SOFTWARE;
      KirinoDecoder *created = nullptr;
      CHECK_EQ(kirino_decoder_create(&run.track, &decode, &created, nullptr), KIRINO_OK);
      decoder.reset(created);
    }
    const auto sent = kirino_decoder_send(decoder.get(), next);
    CHECK(sent == KIRINO_OK || sent == KIRINO_INVALID_DATA);
    for (;;) {
      KirinoFrame *out = nullptr;
      if (kirino_decoder_receive(decoder.get(), &out) != KIRINO_OK)
        break;
      Frame frame(out, kirino_frame_release);
      const auto &v = *kirino_frame_view(out);
      CHECK(v.pts.valid);
      ++frames[v.kind];
    }
  }
  CHECK_GT(frames[KIRINO_MEDIA_VIDEO], 1u);
  CHECK_GT(frames[KIRINO_MEDIA_AUDIO], 19u);
}

void real_clock_origin_and_repeated_byte_seek(const char *name, bool require_utc) {
  File file(path(name));
  auto source = file.source();
  KirinoSourceIdentity *source_identity = nullptr;
  CHECK_EQ(kirino_source_identity_create(&source_identity), KIRINO_OK);
  std::unique_ptr<KirinoSourceIdentity, decltype(&kirino_source_identity_release)> identity(
      source_identity, kirino_source_identity_release);
  KirinoInputConfig input_config{};
  input_config.identity = source_identity;
  input_config.wait_for_mmt_context = true;
  input_config.max_probe_bytes = input_config.max_retained_bytes = 16u << 20;
  input_config.max_probe_milliseconds = 240000;
  input_config.max_probe_reads = 1u << 20;
  KirinoInput *opened = nullptr;
  CHECK_EQ(kirino_input_create(&source, &input_config, &opened), KIRINO_OK);
  std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input(opened, kirino_input_release);
  CHECK_EQ(kirino_input_probe(opened), KIRINO_OK);
  KirinoAnalysisConfig analysis_config{};
  analysis_config.identity = source_identity;
  analysis_config.transport = KIRINO_TRANSPORT_MMT;
  analysis_config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  analysis_config.observe_clock = true;
  KirinoAnalysis *raw = nullptr;
  CHECK_EQ(kirino_analysis_create(&analysis_config, &raw), KIRINO_OK);
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observer(
      raw, kirino_analysis_destroy);
  KirinoDemuxConfig config{};
  config.observer = raw;
  config.max_prepare_bytes = 32u << 20;
  config.max_prepare_milliseconds = config.max_recovery_milliseconds = 240000;
  KirinoDemux *d = nullptr;
  CHECK_EQ(kirino_demux_open_input(opened, &config, &d, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(d, kirino_demux_destroy);
  std::set<uint64_t> bound_tracks;
  size_t bound_audio = 0, bound_video = 0, packets = 0;
  KirinoRecordingOriginView origin{};
  while (packets < 200000 && uint64_t(ftello(file.f)) < (64u << 20)) {
    KirinoPacket *p = nullptr;
    const auto status = kirino_demux_next(d, &p);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(p, kirino_packet_release);
    ++packets;
    const auto *v = kirino_packet_view(p);
    const auto stamp = kirino_packet_clock_stamp(p);
    if (stamp.evidence) {
      bound_tracks.insert(v->track.value);
      if (v->codec == KIRINO_CODEC_HEVC)
        ++bound_video;
      if (v->codec == KIRINO_CODEC_AAC_LATM)
        ++bound_audio;
    }
    CHECK_EQ(kirino_analysis_query_recording_origin(raw, &origin), KIRINO_OK);
    if (origin.media_origin.valid && (!require_utc || origin.estimated_utc.valid))
      break;
  }

  KirinoClockSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(raw, &snapshot), KIRINO_OK);
  const auto *clock = kirino_clock_snapshot_view(snapshot);
  size_t qualified = 0;
  for (size_t i = 0; i < clock->anchor_count; ++i)
    if (clock->anchors[i].kind == KIRINO_TRANSPORT_MMT &&
        clock->anchors[i].value.mmt.qualification == KIRINO_CLOCK_UTC_QUALIFIED)
      ++qualified;

  std::cout << "clock-origin " << name << " packets=" << packets
            << " rawMappings=" << clock->point_count << " boundTracks=" << bound_tracks.size()
            << " boundAudio=" << bound_audio << " boundVideo=" << bound_video
            << " qualifiedNTP=" << qualified << " origin=" << origin.media_origin.value << "/"
            << origin.media_origin.timescale << " UTC=" << origin.estimated_utc.valid
            << " reliability=" << origin.reliability << " originState=" << origin.state
            << " reason=" << origin.reason << " headCoverage=" << origin.head_coverage << std::endl;
  CHECK(origin.media_origin.valid);
  CHECK(origin.head_coverage);
  CHECK_GT(bound_audio, 0u);
  CHECK_GT(bound_video, 0u);
  if (require_utc) {
    CHECK_GT(qualified, 0u);
    CHECK(origin.estimated_utc.valid);
    CHECK_EQ(origin.reliability, KIRINO_RECORDING_RELIABILITY_HEAD_VERIFIED);
  }
  kirino_clock_snapshot_release(snapshot);
  const auto expected = origin;
  for (unsigned seek = 0; seek < 2; ++seek) {
    KirinoByteSeekResult result{};
    CHECK_EQ(kirino_demux_seek_byte(d, file.size / (seek + 2), &result), KIRINO_OK);
    bool bound = false;
    for (unsigned n = 0; n < 30000 && !bound; ++n) {
      KirinoPacket *p = nullptr;
      CHECK_EQ(kirino_demux_next(d, &p), KIRINO_OK);
      Packet packet(p, kirino_packet_release);
      bound = kirino_packet_clock_stamp(p).evidence != nullptr;
    }
    CHECK(bound);
    CHECK_EQ(kirino_analysis_query_recording_origin(raw, &origin), KIRINO_OK);
    CHECK_EQ(origin.origin_identity, expected.origin_identity);
    CHECK_EQ(origin.media_origin.value, expected.media_origin.value);
    CHECK_EQ(origin.media_origin.timescale, expected.media_origin.timescale);
    if (expected.estimated_utc.valid) {
      CHECK(origin.estimated_utc.valid);
      CHECK_EQ(origin.estimated_utc.value, expected.estimated_utc.value);
    }
    std::cout << "clock-seek " << name << " number=" << seek + 1
              << " originIdentity=" << origin.origin_identity
              << " origin=" << origin.media_origin.value << " UTC=" << origin.estimated_utc.valid
              << " reliability=" << origin.reliability << " precision=" << origin.precision << '\n';
  }
}
} // namespace

// A programme boundary that only changes configuration keeps one native epoch
// while the tracks' runs follow their new configuration revisions.
void configuration_boundary_keeps_the_native_epoch(const char *name) {
  File file(path(name));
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
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  std::set<uint64_t> epochs;
  std::map<uint64_t, std::set<uint64_t>> revisions;
  std::map<uint64_t, std::pair<size_t, size_t>> spans; // track -> first and last A/V packet index
  uint64_t previous = 0;
  size_t count = 0;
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
    if (previous && p.epoch != previous)
      std::cerr << "epoch " << previous << " -> " << p.epoch << " codec=" << p.codec
                << " track=" << p.track.value << " revision=" << p.configuration_revision
                << " discontinuity=" << p.discontinuity << '\n';
    previous = p.epoch;
    epochs.insert(p.epoch);
    revisions[p.track.value].insert(p.configuration_revision);
    spans.try_emplace(p.track.value, count, count).first->second.second = count;
    ++count;
  }
  // The boundary changes a track's configuration, or adds or removes a track.
  bool changed = false;
  for (const auto &[track, set] : revisions)
    changed |= set.size() > 1;
  for (const auto &[track, span] : spans)
    changed |= span.first > count / 10 || span.second < count - count / 10;
  std::cerr << "boundary epochs=" << epochs.size() << " tracks=" << revisions.size() << '\n';
  CHECK(changed);
  CHECK_EQ(epochs.size(), 1u);
}

// Broadcast LATM carries one program, so a frame that claims more is
// damaged; the decoder reports it as invalid data and keeps decoding.
void latm_claiming_several_programs_is_invalid_data() {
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
  KirinoDemuxConfig demux_config{};
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &demux_config, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  Decoder decoder{nullptr, kirino_decoder_destroy};
  KirinoTrackID track{};
  uint64_t before = 0, after = 0;
  bool damaged = false;
  const std::vector<uint8_t> several_programs{0x56, 0xe0, 0x02, 0x20, 0x08};
  const auto drain = [&](uint64_t &frames) {
    for (;;) {
      KirinoFrame *frame = nullptr;
      const auto status = kirino_decoder_receive(decoder.get(), &frame);
      if (status != KIRINO_OK) {
        CHECK(status == KIRINO_AGAIN || status == KIRINO_INVALID_DATA);
        return;
      }
      Frame owner(frame, kirino_frame_release);
      ++frames;
    }
  };
  while (after < 8) {
    KirinoPacket *next = nullptr;
    const auto status = kirino_demux_next(raw, &next);
    CHECK_EQ(status, KIRINO_OK);
    Packet packet(next, kirino_packet_release);
    const auto &p = *kirino_packet_view(next);
    if (p.codec != KIRINO_CODEC_AAC_LATM || (decoder && p.track.value != track.value))
      continue;
    if (!decoder) {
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
      KirinoDecodeConfig config{};
      config.epoch = p.epoch;
      KirinoDecoder *created = nullptr;
      CHECK_EQ(kirino_decoder_create(view, &config, &created, nullptr), KIRINO_OK);
      decoder.reset(created);
      track = p.track;
    }
    if (before >= 4 && !damaged) {
      KirinoPacket bad;
      bad.view = p;
      bad.mmt_sample = next->mmt_sample;
      bad.view.payload = several_programs.data();
      bad.view.payload_size = several_programs.size();
      bad.view.pts = bad.view.dts = bad.view.duration = {};
      CHECK_EQ(kirino_decoder_send(decoder.get(), &bad), KIRINO_INVALID_DATA);
      damaged = true;
    }
    const auto sent = kirino_decoder_send(decoder.get(), next);
    CHECK(sent == KIRINO_OK || sent == KIRINO_INVALID_DATA);
    drain(damaged ? after : before);
  }
  CHECK(damaged);
  CHECK(after >= 8u);
}

// A demux opened at a byte position continues an earlier demux's timeline
// when given its origin, so both report the same time for the same sample.
void opened_demux_continues_a_carried_timeline() {
  struct Opened {
    File file;
    KirinoSource source;
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input{nullptr,
                                                                        kirino_input_release};
    std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux{nullptr,
                                                                        kirino_demux_destroy};

    Opened(uint64_t offset, const int64_t *timeline)
        : file(path("bs4k-hlg.mmts")), source(file.source()) {
      fseeko(file.f, off_t(offset), SEEK_SET);
      KirinoInputConfig input_config{};
      input_config.wait_for_mmt_context = true;
      input_config.max_probe_bytes = input_config.max_retained_bytes = 16u << 20;
      input_config.max_probe_milliseconds = 600000;
      input_config.max_probe_reads = 1u << 20;
      KirinoInput *created = nullptr;
      CHECK_EQ(kirino_input_create(&source, &input_config, &created), KIRINO_OK);
      input.reset(created);
      CHECK_EQ(kirino_input_probe(created), KIRINO_OK);
      KirinoDemuxConfig config{};
      if (timeline) {
        config.has_mmt_timeline_origin = true;
        config.mmt_timeline_origin_us = *timeline;
      }
      KirinoDemux *raw = nullptr;
      CHECK_EQ(kirino_demux_open_input(created, &config, &raw, nullptr), KIRINO_OK);
      demux.reset(raw);
    }

    KirinoTime first() {
      KirinoPacket *next = nullptr;
      CHECK_EQ(kirino_demux_next(demux.get(), &next), KIRINO_OK);
      Packet packet(next, kirino_packet_release);
      return kirino_packet_view(next)->pts;
    }
  };

  Opened head(0, nullptr);
  int64_t timeline = 0;
  CHECK_EQ(kirino_demux_mmt_timeline_origin(head.demux.get(), &timeline), KIRINO_AGAIN);
  head.first();
  CHECK_EQ(kirino_demux_mmt_timeline_origin(head.demux.get(), &timeline), KIRINO_OK);
  KirinoByteSeekResult result{};
  CHECK_EQ(kirino_demux_seek_byte(head.demux.get(), head.file.size / 2, &result), KIRINO_OK);
  const auto sought = head.first();
  Opened carried(result.seek_offset, &timeline);
  const auto continued = carried.first();
  CHECK_EQ(continued.timescale, sought.timescale);
  CHECK_EQ(continued.value, sought.value);
  Opened fresh(result.seek_offset, nullptr);
  CHECK(fresh.first().value != sought.value);
}

// A finite MMT recording's duration comes from its head and tail windows: a
// tail demux continues the head's timeline, so the sequential end time of
// the whole recording matches the estimate.
void endpoint_duration(const char *name, double sequential_end) {
  File file(path(name)), tail(path(name));
  auto source = file.source(), probe = tail.source();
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
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open_input(input, &config, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_demux_time_info(raw, &time), KIRINO_UNSUPPORTED);
  KirinoRecordingProbeConfig probe_config{};
  probe_config.source_consistency_checked = true;
  CHECK_EQ(kirino_demux_probe_time_info(raw, &probe, &probe_config), KIRINO_OK);
  CHECK_EQ(kirino_demux_time_info(raw, &time), KIRINO_OK);
  CHECK_EQ(time.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK_EQ(time.basis, KIRINO_TIME_BOUNDED_ENDPOINTS);
  CHECK(time.origin_observed);
  CHECK(!time.time_seek_supported);
  CHECK(!time.known_seek_range);
  const double duration = double(time.duration.value) / time.duration.timescale;
  std::cerr << name << " duration=" << duration << " read=" << time.read_bytes
            << " ms=" << time.elapsed_milliseconds << '\n';
  CHECK(std::abs(duration - sequential_end) < 0.001);
  CHECK(time.read_bytes <= KIRINO_RECORDING_PROBE_BYTES);
}

static void synthetic_pq() {
  constexpr auto recording = "hevc-pq-hdr10.mmts";
  std::ifstream raw(path("hevc-pq-hdr10.hevc"), std::ios::binary);
  CHECK(raw);
  std::vector<uint8_t> elementary{std::istreambuf_iterator<char>(raw), {}};
  CHECK(elementary.size() >= 4);
  auto wire = mmt_live_fixture::valid_wire(1, uint64_t(100) << 32, 1, true, elementary);
  std::ofstream output(path(recording), std::ios::binary);
  output.write(reinterpret_cast<const char *>(wire.data()), wire.size());
  output.close();
  CHECK(output);
  const auto tracks = decode(
      recording, 1u << 20, 8u << 20,
      [](const auto &tracks) {
        return std::any_of(tracks.begin(), tracks.end(), [](const auto &item) {
          return item.second.kind == KIRINO_MEDIA_VIDEO && item.second.frames != 0;
        });
      },
      false);
  const auto video = std::find_if(tracks.begin(), tracks.end(), [](const auto &item) {
    return item.second.codec == KIRINO_CODEC_HEVC;
  });
  CHECK(video != tracks.end());
  CHECK_GT(video->second.frames, 0u);
  const auto &frame = video->second.first;
  CHECK_EQ(frame.bit_depth, 10);
  CHECK_EQ(frame.colour_primaries, 9);
  CHECK_EQ(frame.colour_transfer, 16);
  CHECK_EQ(frame.colour_matrix, 9);
  std::cout << "PASS synthetic MMT HEVC 10-bit PQ decode\n";
}

int main(int argc, char **argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "pq") {
      synthetic_pq();
      return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "boundary") {
      configuration_boundary_keeps_the_native_epoch(argv[2]);
      return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "duration") {
      endpoint_duration("bs8k-multichannel.mmts", 26.015);
      endpoint_duration("bs4k-hlg.mmts", 251.831);
      return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "timeline") {
      opened_demux_continues_a_carried_timeline();
      return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "latm") {
      latm_claiming_several_programs_is_invalid_data();
      return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "clock8") {
      real_clock_origin_and_repeated_byte_seek("bs8k-multichannel.mmts", true);
      return 0;
    }
    real_clock_origin_and_repeated_byte_seek("bs4k-hlg.mmts", false);
    real_clock_origin_and_repeated_byte_seek("bs8k-multichannel.mmts", true);
    if (argc > 1 && std::string(argv[1]) == "clock")
      return 0;
    bs4k_hevc_main10_and_stereo_latm();
    bs8k_multichannel_latm();
    latm_claiming_several_programs_is_invalid_data();
    bs8k_runs_follow_configuration_and_epoch();
    bs8k_b62_documents_select_and_render();
    bs4k_byte_seek_reacquires_and_decodes();
    opened_demux_continues_a_carried_timeline();
    endpoint_duration("bs8k-multichannel.mmts", 26.015);
    endpoint_duration("bs4k-hlg.mmts", 251.831);
    std::cout << "PASS MMT HEVC/LATM decode from supplied BS4K/BS8K recordings\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
