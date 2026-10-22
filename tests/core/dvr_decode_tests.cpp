// SPDX-License-Identifier: MPL-2.0
#include "dvr_writer_fixture.hpp"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include <iostream>
#include <map>
using namespace dvr_test;

void shift_timestamps(Bytes &bytes, uint64_t delta) {
  constexpr uint64_t mask = (uint64_t(1) << 33) - 1;
  for (size_t at = 0; at + 188 <= bytes.size(); at += 188) {
    auto p = bytes.data() + at;
    CHECK_EQ(p[0], 0x47);
    if ((p[3] & 0x20) && p[4] >= 7 && p[4] <= 183 && (p[5] & 0x10)) {
      auto t = ((uint64_t(p[6]) << 25) | (uint64_t(p[7]) << 17) | (uint64_t(p[8]) << 9) |
                (uint64_t(p[9]) << 1) | (p[10] >> 7));
      t = (t + delta) & mask;
      p[6] = t >> 25;
      p[7] = t >> 17;
      p[8] = t >> 9;
      p[9] = t >> 1;
      p[10] = uint8_t((p[10] & 127) | ((t & 1) << 7));
    }
    if (!(p[1] & 0x40) || !(p[3] & 0x10))
      continue;
    size_t off = (p[3] & 0x20) ? 5 + p[4] : 4;
    if (off + 14 > 188 || p[off] || p[off + 1] || p[off + 2] != 1 || (p[off + 7] & 0x80) == 0)
      continue;
    auto stamp = [&](size_t n) {
      auto q = p + off + n;
      auto t = ((uint64_t(q[0] & 14) << 29) | (uint64_t(q[1]) << 22) |
                (uint64_t(q[2] & 254) << 14) | (uint64_t(q[3]) << 7) | (q[4] >> 1));
      t = (t + delta) & mask;
      q[0] = uint8_t((q[0] & 0xf1) | ((t >> 29) & 14));
      q[1] = t >> 22;
      q[2] = uint8_t(((t >> 14) & 254) | 1);
      q[3] = t >> 7;
      q[4] = uint8_t(((t << 1) & 254) | 1);
    };
    stamp(9);
    if ((p[off + 7] & 0xc0) == 0xc0 && off + 19 <= 188)
      stamp(14);
  }
}

void test_positioned_packets_decode_in_admitted_clock_without_changing_ts() {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/avc-stereo.ts",
                     std::ios::binary);
  CHECK(file.good());
  Bytes bytes{std::istreambuf_iterator<char>(file), {}};
  shift_timestamps(bytes, (uint64_t(1) << 33) - 180000);
  auto limits = write_limits();
  limits.max_total_bytes = 64 * 1024 * 1024;
  limits.max_past_bytes = bytes.size() + 188;
  limits.max_future_bytes = 0;
  limits.max_index_bytes = 8 * 1024 * 1024;
  limits.max_index_entries = 16384;
  KirinoDVR *raw = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d(raw, kirino_dvr_release);
  CHECK_EQ(kirino_dvr_feed(raw, bytes.data(), bytes.size(), 0), KIRINO_OK);
  CHECK_EQ(kirino_dvr_finish(raw, KIRINO_DVR_INPUT_ENDED), KIRINO_OK);
  const kirino::dvr::AccessPoint *point = nullptr;
  for (const auto &p : raw->index->points())
    if (p.random_access && p.pid == 0x100) {
      point = &p;
      break;
    }
  CHECK(point);
  KirinoDVRReaderResult reader{};
  auto position = point->position;
  CHECK_EQ(kirino_dvr_reader_create(raw, &position, &reader), KIRINO_OK);
  CHECK(reader.reader);
  std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)> owned(
      reader.reader, kirino_dvr_reader_release);
  auto source = kirino_dvr_reader_source(reader.reader);
  auto binding = reader.clock;
  binding.expanded_pcr90k += int64_t(1) << 33;
  binding.target_pts90k += int64_t(1) << 33;
  KirinoAnalysisConfig ac{};
  ac.identity = kirino_dvr_identity(raw);
  ac.observe_clock = true;
  ac.mode = KIRINO_ANALYSIS_CONTINUOUS;
  ac.service_id = binding.ts_service_id;
  KirinoAnalysis *analysis = nullptr;
  CHECK_EQ(kirino_analysis_create(&ac, &analysis), KIRINO_OK);
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observed(
      analysis, kirino_analysis_destroy);
  KirinoDemuxConfig config{};
  config.observer = analysis;
  config.service_id = binding.ts_service_id;
  config.dvr_clock = &binding;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &demux), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> input(demux, kirino_demux_destroy);
  binding = {}; // open must copy the caller's binding.
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux, &catalog), KIRINO_OK);
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> retained(
      catalog, kirino_catalog_release);
  std::map<int32_t, std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>> decoders;
  auto view = kirino_catalog_view(catalog);
  KirinoDecodeConfig dc{};
  dc.video_path = KIRINO_DECODE_SOFTWARE;
  for (size_t n = 0; n < view->track_count; ++n) {
    auto track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_VIDEO && track.kind != KIRINO_MEDIA_AUDIO)
      continue;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&track, &dc, &decoder), KIRINO_OK);
    decoders.emplace(track.track_id,
                     decltype(decoders)::mapped_type(decoder, kirino_decoder_destroy));
  }
  size_t packets = 0, frames = 0, clocked = 0;
  auto receive = [&](KirinoDecoder *decoder) {
    for (;;) {
      KirinoFrame *frame = nullptr;
      auto s = kirino_decoder_receive(decoder, &frame);
      if (s == KIRINO_AGAIN || s == KIRINO_END)
        break;
      CHECK_EQ(s, KIRINO_OK);
      auto v = kirino_frame_view(frame);
      CHECK(v->pts.valid);
      CHECK_GT(v->pts.value * __int128(90000) / v->pts.timescale, (int64_t(2) << 33) - 180000);
      ++frames;
      kirino_frame_release(frame);
    }
  };
  for (;;) {
    KirinoPacket *packet = nullptr;
    auto status = kirino_demux_next(demux, &packet);
    if (status == KIRINO_END)
      break;
    CHECK_EQ(status, KIRINO_OK);
    auto p = kirino_packet_view(packet);
    CHECK_EQ(p->epoch, 0u);
    if (p->pts.valid) {
      CHECK_GT(p->pts.value, (int64_t(2) << 33) - 180000);
      ++packets;
    }
    if (kirino_packet_clock_stamp(packet).evidence)
      ++clocked;
    auto found = decoders.find(p->track_id);
    if (found != decoders.end()) {
      status = kirino_decoder_send(found->second.get(), packet);
      if (status == KIRINO_AGAIN) {
        receive(found->second.get());
        status = kirino_decoder_send(found->second.get(), packet);
      }
      CHECK_EQ(status, KIRINO_OK);
      receive(found->second.get());
    }
    kirino_packet_release(packet);
  }
  CHECK_GT(packets, 10u);
  CHECK_GT(frames, 10u);
  CHECK_GT(clocked, 0u);
  Bytes unchanged(bytes.size());
  CHECK_EQ(raw->store->copy(0, unchanged), bytes.size());
  CHECK_EQ(unchanged, bytes);
}

int main() {
  try {
    test_positioned_packets_decode_in_admitted_clock_without_changing_ts();
    std::cout << "dvr_decode: 1 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
