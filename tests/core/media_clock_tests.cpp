// SPDX-License-Identifier: MPL-2.0
#include "ts_fixture.hpp"
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <map>
#include <memory>
template <class T, auto Release> using Owned = std::unique_ptr<T, decltype(Release)>;
using Frame = Owned<KirinoFrame, kirino_frame_release>;

static void owned_provenance(const char *name, bool clock_enabled = true) {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/" + name + ".ts",
                     std::ios::binary);
  CHECK(file.good());
  fixture::MemorySource input({std::istreambuf_iterator<char>(file), {}});
  auto source = input.source();
  KirinoAnalysisConfig config{};
  config.mode = KIRINO_ANALYSIS_CONTINUOUS;
  config.observe_clock = clock_enabled;
  KirinoAnalysis *a = nullptr;
  CHECK_EQ(kirino_analysis_create(&config, &a), KIRINO_OK);
  Owned<KirinoAnalysis, kirino_analysis_destroy> analysis(a, kirino_analysis_destroy);
  KirinoDemuxConfig dc{};
  dc.observer = a;
  KirinoDemux *d = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &dc, &d), KIRINO_OK);
  Owned<KirinoDemux, kirino_demux_destroy> demux(d, kirino_demux_destroy);
  KirinoCatalog *c = nullptr;
  CHECK_EQ(kirino_demux_catalog(d, &c), KIRINO_OK);
  Owned<KirinoCatalog, kirino_catalog_release> catalog(c, kirino_catalog_release);
  std::map<int, Owned<KirinoDecoder, kirino_decoder_destroy>> decoders;
  auto &cv = *kirino_catalog_view(c);
  for (size_t n = 0; n < cv.track_count; ++n) {
    auto &t = cv.tracks[n];
    if (t.kind != KIRINO_MEDIA_VIDEO)
      continue;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&t, nullptr, &decoder, nullptr), KIRINO_OK);
    decoders.emplace(t.id.value,
                     Owned<KirinoDecoder, kirino_decoder_destroy>(decoder, kirino_decoder_destroy));
  }
  size_t packets = 0, proved_packets = 0, frames = 0, proved_frames = 0;
  std::vector<Frame> retained;
  auto receive = [&](KirinoDecoder *decoder) {
    for (;;) {
      KirinoFrame *f = nullptr;
      auto status = kirino_decoder_receive(decoder, &f);
      if (status == KIRINO_AGAIN || status == KIRINO_END)
        break;
      CHECK_EQ(status, KIRINO_OK);
      Frame frame(f, kirino_frame_release);
      ++frames;
      const auto position = kirino_frame_view(f)->source_position;
      CHECK(position.observation.source.value != 0);
      CHECK(position.physical_offset >= 0);
      CHECK(size_t(position.physical_offset) < input.bytes.size());
      auto stamp = kirino_frame_clock_stamp(f);
      if (stamp.evidence) {
        ++proved_frames;
        CHECK(stamp.time.valid);
        CHECK_EQ(stamp.native_epoch, kirino_frame_view(f)->epoch);
        retained.push_back(std::move(frame));
      }
    }
  };
  for (;;) {
    KirinoPacket *p = nullptr;
    auto status = kirino_demux_next(d, &p);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    Owned<KirinoPacket, kirino_packet_release> packet(p, kirino_packet_release);
    auto found = decoders.find(kirino_packet_view(p)->track.value);
    if (found == decoders.end())
      continue;
    ++packets;
    proved_packets += kirino_packet_clock_stamp(p).evidence != nullptr;
    while ((status = kirino_decoder_send(found->second.get(), p)) == KIRINO_AGAIN)
      receive(found->second.get());
    CHECK_EQ(status, KIRINO_OK);
    receive(found->second.get());
  }
  for (auto &[pid, decoder] : decoders) {
    auto status = kirino_decoder_drain(decoder.get());
    while (status == KIRINO_AGAIN) {
      receive(decoder.get());
      status = kirino_decoder_drain(decoder.get());
    }
    CHECK(status == KIRINO_OK || status == KIRINO_END);
    receive(decoder.get());
  }
  std::cout << name << " packets=" << packets << " proved=" << proved_packets
            << " frames=" << frames << " proved=" << proved_frames << '\n';
  if (!clock_enabled) {
    CHECK_EQ(proved_packets, 0u);
    CHECK_EQ(proved_frames, 0u);
    CHECK_GT(frames, 0u);
    return;
  }
  CHECK_GT(proved_packets, 0u);
  CHECK_GT(proved_frames, 0u);
  CHECK_EQ(proved_frames, proved_packets);
  KirinoClockSnapshot *clock = nullptr;
  KirinoSISnapshot *si = nullptr;
  CHECK_EQ(kirino_analysis_clock_snapshot(a, &clock), KIRINO_OK);
  CHECK_EQ(kirino_analysis_snapshot(a, 0, &si), KIRINO_OK);
  Owned<KirinoClockSnapshot, kirino_clock_snapshot_release> cs(clock,
                                                               kirino_clock_snapshot_release);
  Owned<KirinoSISnapshot, kirino_si_snapshot_release> ss(si, kirino_si_snapshot_release);
  decoders.clear();
  catalog.reset();
  demux.reset();
  analysis.reset();
  auto *v = kirino_clock_snapshot_view(clock);
  CHECK_GT(v->interval_count, 0u);
  auto service = v->intervals[0].service;
  for (const auto &f : retained) {
    auto stamp = kirino_frame_clock_stamp(f.get());
    CHECK(stamp.evidence);
    KirinoProgramProjection *p = nullptr;
    CHECK_EQ(kirino_program_project(si, clock, service, stamp, &p), KIRINO_OK);
    const auto reason = kirino_program_projection_view(p)->reason;
    CHECK(reason == KIRINO_PROJECTION_NO_UTC || reason == KIRINO_PROJECTION_OUTSIDE_COVERAGE);
    kirino_program_projection_release(p);
    ++stamp.native_epoch;
    CHECK_EQ(kirino_program_project(si, clock, service, stamp, &p), KIRINO_OK);
    CHECK_EQ(kirino_program_projection_view(p)->state, KIRINO_PROJECTION_STALE);
    kirino_program_projection_release(p);
  }
}

int main() {
  try {
    owned_provenance("mpeg2-mono", false);
    owned_provenance("mpeg2-mono");
    owned_provenance("avc-stereo");
    std::cout << "media_clock: 2/2 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
