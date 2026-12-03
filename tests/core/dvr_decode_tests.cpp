// SPDX-License-Identifier: MPL-2.0
#include "dvr_writer_fixture.hpp"
#include "kirino/decode.h"
#include "kirino/demux.h"
#include "ts_fixture.hpp"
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
  limits.max_past_bytes = uint64_t(bytes.size()) + 188;
  limits.max_future_bytes = 0;
  limits.max_index_bytes = 8 * 1024 * 1024;
  limits.max_index_entries = 16384;
  KirinoDVR *raw = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d(raw, kirino_dvr_release);
  CHECK_EQ(kirino_dvr_feed(raw, bytes.data(), bytes.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_finish(raw, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  const kirino::dvr::AccessPoint *point = nullptr;
  for (const auto &p : raw->ts_index()->points())
    if (p.random_access() && p.pid == 0x100) {
      point = &p;
      break;
    }
  CHECK(point);
  KirinoDVRReaderResult reader{};
  auto position = raw->ts_index()->position(*point);
  CHECK_EQ(kirino_dvr_reader_create(raw, &position, &reader, nullptr), KIRINO_OK);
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
  ac.selection = {KIRINO_SERVICE_TS, {.ts_service_id = binding.ts_service_id}};
  KirinoAnalysis *analysis = nullptr;
  CHECK_EQ(kirino_analysis_create(&ac, &analysis), KIRINO_OK);
  std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)> observed(
      analysis, kirino_analysis_destroy);
  KirinoDemuxConfig config{};
  config.observer = analysis;
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = binding.ts_service_id}};
  config.dvr_clock = &binding;
  KirinoDemux *demux = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &config, &demux), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> input(demux, kirino_demux_destroy);
  binding = {};
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(demux, &catalog), KIRINO_OK);
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> retained(
      catalog, kirino_catalog_release);
  std::map<uint64_t, std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>> decoders;
  auto view = kirino_catalog_view(catalog);
  KirinoDecodeConfig dc{};
  dc.video_path = KIRINO_DECODE_SOFTWARE;
  for (size_t n = 0; n < view->track_count; ++n) {
    auto track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_VIDEO && track.kind != KIRINO_MEDIA_AUDIO)
      continue;
    KirinoDecoder *decoder = nullptr;
    CHECK_EQ(kirino_decoder_create(&track, &dc, &decoder, nullptr), KIRINO_OK);
    decoders.emplace(track.id.value,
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
    auto found = decoders.find(p->track.value);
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

struct DecodedArtifact {
  size_t video = 0, samples = 0;
  uint64_t pcm_hash = 14695981039346656037ULL;
  std::vector<std::array<int64_t, 3>> times;
  bool operator==(const DecodedArtifact &) const = default;
};

DecodedArtifact decode_source(KirinoSource source) {
  KirinoDemux *raw = nullptr;
  CHECK_EQ(kirino_demux_open(&source, nullptr, &raw), KIRINO_OK);
  std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)> demux(raw, kirino_demux_destroy);
  KirinoCatalog *catalog = nullptr;
  CHECK_EQ(kirino_demux_catalog(raw, &catalog), KIRINO_OK);
  std::unique_ptr<KirinoCatalog, decltype(&kirino_catalog_release)> held(catalog,
                                                                         kirino_catalog_release);
  std::map<uint64_t, std::unique_ptr<KirinoDecoder, decltype(&kirino_decoder_destroy)>> decoders;
  auto view = kirino_catalog_view(catalog);
  KirinoDecodeConfig config{};
  config.video_path = KIRINO_DECODE_SOFTWARE;
  for (size_t n = 0; n < view->track_count; ++n) {
    const auto &track = view->tracks[n];
    if (track.kind != KIRINO_MEDIA_VIDEO && track.kind != KIRINO_MEDIA_AUDIO)
      continue;
    KirinoDecoder *d = nullptr;
    CHECK_EQ(kirino_decoder_create(&track, &config, &d, nullptr), KIRINO_OK);
    decoders.emplace(track.id.value, decltype(decoders)::mapped_type(d, kirino_decoder_destroy));
  }
  DecodedArtifact result;
  auto receive = [&](KirinoDecoder *d) {
    for (;;) {
      KirinoFrame *f = nullptr;
      auto s = kirino_decoder_receive(d, &f);
      if (s == KIRINO_END || s == KIRINO_AGAIN)
        break;
      CHECK_EQ(s, KIRINO_OK);
      const auto *v = kirino_frame_view(f);
      CHECK(v->pts.valid);
      result.times.push_back({v->kind, v->pts.value, v->pts.timescale});
      if (v->kind == KIRINO_MEDIA_VIDEO)
        ++result.video;
      else {
        result.samples += v->sample_count;
        for (size_t channel = 0; channel < v->plane_count; ++channel)
          for (size_t i = 0; i < v->sample_count * sizeof(float); ++i)
            result.pcm_hash = (result.pcm_hash ^ v->planes[channel].data[i]) * 1099511628211ULL;
      }
      kirino_frame_release(f);
    }
  };
  for (;;) {
    KirinoPacket *p = nullptr;
    auto s = kirino_demux_next(raw, &p);
    if (s == KIRINO_END)
      break;
    CHECK_EQ(s, KIRINO_OK);
    auto found = decoders.find(kirino_packet_view(p)->track.value);
    if (found != decoders.end()) {
      s = kirino_decoder_send(found->second.get(), p);
      if (s == KIRINO_AGAIN) {
        receive(found->second.get());
        s = kirino_decoder_send(found->second.get(), p);
      }
      CHECK_EQ(s, KIRINO_OK);
      receive(found->second.get());
    }
    kirino_packet_release(p);
  }
  for (auto &[id, d] : decoders) {
    (void)id;
    auto s = kirino_decoder_drain(d.get());
    while (s == KIRINO_AGAIN) {
      receive(d.get());
      s = kirino_decoder_drain(d.get());
    }
    CHECK(s == KIRINO_OK || s == KIRINO_END);
    receive(d.get());
  }
  return result;
}

DecodedArtifact decode_artifact(Bytes bytes) {
  fixture::MemorySource memory(std::move(bytes));
  return decode_source(memory.source());
}

void test_audio_inventory_changes_preserve_decoded_dvr_media() {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/avc-stereo.ts",
                     std::ios::binary);
  CHECK(file.good());
  Bytes original{std::istreambuf_iterator<char>(file), {}};
  Bytes changed = original;
  std::array<size_t, 3> versions{};
  for (size_t at = 0; at + 188 <= changed.size(); at += 188) {
    auto packet = changed.data() + at;
    auto pid = ((packet[1] & 31) << 8) | packet[2];
    if (pid != 0x1000 || !(packet[1] & 0x40) || !(packet[3] & 0x10))
      continue;
    size_t payload = (packet[3] & 0x20) ? 5 + packet[4] : 4;
    CHECK(payload < 188);
    auto start = payload + 1 + packet[payload];
    CHECK(start + 3 < 188);
    auto length = 3 + ((packet[start + 1] & 15) << 8) + packet[start + 2];
    CHECK_LE(start + length, 188u);
    CHECK_EQ(packet[start], 2);
    Bytes section(packet + start, packet + start + length - 4);
    auto version = std::min(size_t(2), at * 3 / changed.size());
    ++versions[version];
    section[5] = uint8_t(0xc1 | (version << 1));
    if (version == 1)
      section.insert(section.end(), {0x0f, 0xe1, 2, 0xf0, 0});
    auto section_length = section.size() + 1;
    section[1] = uint8_t(0xb0 | (section_length >> 8));
    section[2] = uint8_t(section_length);
    si_test::checksum(section);
    CHECK_LE(start + section.size(), 188u);
    std::fill(packet + start, packet + 188, 0xff);
    std::copy(section.begin(), section.end(), packet + start);
  }
  for (auto count : versions)
    CHECK_GT(count, 0u);
  const auto baseline = decode_artifact(original);
  CHECK_GT(baseline.video, 0u);
  CHECK_GT(baseline.samples, 0u);
  CHECK_EQ(decode_artifact(changed), baseline);
  auto limits = write_limits();
  limits.max_total_bytes = 64 * 1024 * 1024;
  limits.max_past_bytes = uint64_t(changed.size()) + 188;
  limits.max_index_bytes = 8 * 1024 * 1024;
  limits.max_index_entries = 16384;
  KirinoDVR *raw = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw, nullptr), KIRINO_OK);
  std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d(raw, kirino_dvr_release);
  CHECK_EQ(kirino_dvr_feed(raw, changed.data(), changed.size(), 0, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_dvr_finish(raw, KIRINO_DVR_INPUT_ENDED, nullptr), KIRINO_OK);
  const auto &points = raw->ts_index()->points();
  auto first = std::find_if(points.begin(), points.end(), [](const auto &point) {
    return point.random_access() && point.pid == 0x100;
  });
  CHECK(first != points.end());
  auto pos = raw->ts_index()->position(*first);
  CHECK_EQ(points.back().epoch, pos.timeline_epoch);
  KirinoDVRReaderResult reader{};
  CHECK_EQ(kirino_dvr_reader_create(raw, &pos, &reader, nullptr), KIRINO_OK);
  CHECK(reader.reader);
  std::unique_ptr<KirinoDVRReader, decltype(&kirino_dvr_reader_release)> owned(
      reader.reader, kirino_dvr_reader_release);
  Bytes expected(original.begin() + reader.clock.bootstrap_begin, original.end());
  CHECK_EQ(decode_source(kirino_dvr_reader_source(reader.reader)), decode_artifact(expected));
}

void test_stored_artifact_matches_complete_pcm_video_and_timestamps() {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/fixtures/avc-stereo.ts",
                     std::ios::binary);
  CHECK(file.good());
  Bytes original{std::istreambuf_iterator<char>(file), {}};
  auto baseline = decode_artifact(original);
  CHECK_GT(baseline.video, 0u);
  CHECK_GT(baseline.samples, 0u);
  auto limits = write_limits();
  limits.max_total_bytes = 64 * 1024 * 1024;
  limits.max_past_bytes = uint64_t(original.size()) + 188;
  limits.max_index_bytes = 8 * 1024 * 1024;
  limits.max_index_entries = 16384;
  limits.max_export_pin_bytes = 16 * 1024 * 1024;
  KirinoDVR *d = nullptr;
  CHECK_EQ(kirino_dvr_create(nullptr, &limits, &d, nullptr), KIRINO_OK);
  for (size_t offset = 0; offset < original.size();) {
    auto count = std::min(size_t(65424), original.size() - offset);
    CHECK_EQ(kirino_dvr_feed(d, original.data() + offset, count, offset, nullptr), KIRINO_OK);
    offset += count;
  }
  KirinoDVRSnapshot *s = nullptr;
  CHECK_EQ(kirino_dvr_snapshot(d, &s, nullptr), KIRINO_OK);
  auto view = kirino_dvr_snapshot_view(s);
  CHECK_GT(view->range_count, 0u);
  Directory directory;
  KirinoTSWriteJob *job = nullptr;
  CHECK_EQ(kirino_dvr_export_create(d, &view->ranges[0], directory.file().c_str(), nullptr, &job,
                                    nullptr),
           KIRINO_OK);
  auto result = drain(job);
  auto saved = read_file(directory.file());
  auto stored = kirino_ts_write_result_view(result);
  CHECK_EQ(saved,
           Bytes(original.begin() + stored->begin_offset, original.begin() + stored->end_offset));
  CHECK_EQ(decode_artifact(saved), baseline);
  std::cout << "stored artifact: video=" << baseline.video << " audio_samples=" << baseline.samples
            << " pcm_hash=" << baseline.pcm_hash << '\n';
  kirino_ts_write_result_release(result);
  kirino_ts_write_job_release(job);
  kirino_dvr_snapshot_release(s);
  kirino_dvr_release(d);
}

int main() {
  try {
    test_positioned_packets_decode_in_admitted_clock_without_changing_ts();
    test_stored_artifact_matches_complete_pcm_video_and_timestamps();
    test_audio_inventory_changes_preserve_decoded_dvr_media();
    std::cout << "dvr_decode: 3 passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
