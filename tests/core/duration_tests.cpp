// SPDX-License-Identifier: MPL-2.0
#include "decoder_entry_probe.h"
#include "demux/adts_inspection.hpp"
#include "demux/demux_internal.hpp"
#include "si/si_internal.hpp"
#include "si_fixture.hpp"
#include "ts_fixture.hpp"
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <future>
#include <iostream>
#include <kirino/decode.h>
#include <kirino/demux.h>
#include <kirino/timing.h>
#include <memory>
#include <mutex>
using Demux = std::unique_ptr<KirinoDemux, decltype(&kirino_demux_destroy)>;

static fixture::Bytes bytes(const char *name) {
  std::ifstream file(std::string(KIRINO_TEST_ROOT) + "/.local/acceptance/" + name,
                     std::ios::binary | std::ios::ate);
  CHECK(file.good());
  const auto length = file.tellg();
  CHECK_GT(length, 0);
  fixture::Bytes result(static_cast<size_t>(length));
  file.seekg(0);
  file.read(reinterpret_cast<char *>(result.data()), static_cast<std::streamsize>(result.size()));
  CHECK_EQ(file.gcount(), static_cast<std::streamsize>(result.size()));
  return result;
}

static Demux open(fixture::MemorySource &input) {
  auto source = input.source();
  KirinoDemuxConfig c{};
  c.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  KirinoDemux *d = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &c, &d), KIRINO_OK);
  return {d, kirino_demux_destroy};
}

static void positive_control() {
  KirinoTrackView track{};
  track.id = {{1}, 0x100000001};
  track.service = {{1}, 0x100000000};
  track.observation = {{1}, 1};
  track.configuration_revision = 1;
  track.codec = KIRINO_CODEC_AAC;
  track.kind = KIRINO_MEDIA_AUDIO;
  track.framing = KIRINO_PAYLOAD_AAC_ADTS;
  track.time_base_num = 1;
  track.time_base_den = 90000;
  KirinoDecoder *d = nullptr;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &d, nullptr), KIRINO_OK);
  CHECK_EQ(kirino_decoder_drain(d), KIRINO_OK);
  KirinoFrame *f = nullptr;
  CHECK_EQ(kirino_decoder_receive(d, &f), KIRINO_END);
  kirino_decoder_destroy(d);
  auto n = kirino_test_decoder_entries();
  CHECK_GT(n.opens, 0);
  CHECK_GT(n.sends, 0);
  CHECK_GT(n.receives, 0);
}

static void query_is_cheap_and_duration_unknown_is_not_zero() {
  fixture::MemorySource input(bytes("steady.ts"));
  auto d = open(input);
  auto reads = input.read_calls;
  KirinoRecordingTimeInfo t{};
  for (int i = 0; i < 10000; ++i)
    CHECK_EQ(kirino_demux_time_info(d.get(), &t), KIRINO_OK);
  CHECK_EQ(t.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!t.duration.valid);
  CHECK(!t.known_seek_range);
  CHECK(t.time_seek_supported);
  CHECK_EQ(input.read_calls, reads);
}

static void read_ahead_eof_is_not_complete_media_observation() {
  auto small = bytes("first-video.ts");
  fixture::MemorySource input(std::move(small));
  auto demux = open(input);
  for (int i = 0; !demux->io.whole_resource_read() && i < 1000; ++i) {
    KirinoPacket *packet = nullptr;
    CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_OK);
    kirino_packet_release(packet);
  }
  CHECK(demux->io.whole_resource_read());
  KirinoRecordingTimeInfo value{};
  CHECK_EQ(kirino_demux_time_info(demux.get(), &value), KIRINO_OK);
  CHECK_EQ(value.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!value.complete_input);
}

static KirinoRecordingTimeInfo probe(const char *name, KirinoDurationConfidence expected) {
  fixture::MemorySource input(bytes(name));
  auto source = input.source();
  KirinoRecordingProbeConfig c{};
  c.service_id = 1;
  c.source_consistency_checked = true;
  auto before = kirino_test_decoder_entries();
  KirinoRecordingTimeInfo result{};
  auto status = kirino_recording_time_probe(&source, &c, &result);
  auto after = kirino_test_decoder_entries();
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
  std::cout << name << " status=" << status << " confidence=" << result.confidence
            << " reason=" << result.reason << " full=" << result.complete_input
            << " origin=" << result.origin_observed << " first=" << result.observed_start.value
            << " end=" << result.observed_end.value << " bytes=" << result.read_bytes
            << " reads=" << result.read_count << std::endl;
  CHECK_EQ(status, KIRINO_OK);
  CHECK_EQ(result.confidence, expected);
  CHECK_LE(result.read_bytes, uint64_t(KIRINO_RECORDING_PROBE_BYTES));
  CHECK_LE(result.read_count, uint64_t(KIRINO_RECORDING_PROBE_READS));
  CHECK_LE(result.elapsed_milliseconds, 1100u);
  CHECK_EQ(input.references, 1);
  return result;
}

static void complete_and_wrap_evidence() {
  for (auto name : {"steady.ts", "wrap.ts"}) {
    auto t = probe(name, KIRINO_DURATION_CONFIRMED);
    CHECK(t.duration.valid);
    CHECK(t.complete_input);
    CHECK(t.origin_observed);
    auto seconds = double(t.duration.value) / t.duration.timescale;
    CHECK(seconds > 3.95 && seconds < 4.10);
  }
  auto discontinuous = probe("pts_backward.ts", KIRINO_DURATION_UNKNOWN);
  CHECK(!discontinuous.duration.valid);
  CHECK_EQ(discontinuous.reason, KIRINO_TIME_DISCONTINUITY);
}

static void same_pcr_does_not_join_new_pid_timestamps() {
  auto input_bytes = bytes("first.ts");
  auto second = bytes("live-new-pids.ts");
  for (size_t n = 0; n + 188 <= second.size(); n += 188) {
    auto *packet = second.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
      continue;
    auto start = 4 + ((packet[3] & 0x20) ? packet[4] + 1 : 0);
    start += packet[start] + 1;
    auto *section = packet + start;
    auto size = 3 + ((section[1] & 15) << 8) + section[2];
    CHECK_LE(size, 188 - start);
    section[5] = 0xc3;
    section[8] = 0xe1;
    section[9] = 0; // Same PCR PID as the first segment.
    fixture::Bytes payload(section, section + size - 4);
    auto crc = fixture::crc(payload);
    for (int b = 0; b < 4; ++b)
      section[size - 4 + b] = crc >> (24 - 8 * b);
  }
  input_bytes.insert(input_bytes.end(), second.begin(), second.end());
  fixture::MemorySource input(input_bytes);
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  config.service_id = 1;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
  CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(time.reason, KIRINO_TIME_DISCONTINUITY);
  CHECK(!time.duration.valid);
  fixture::MemorySource playback(bytes("steady.ts"));
  auto demux = open(playback);
  fixture::MemorySource separate(std::move(input_bytes));
  auto separate_source = separate.source();
  CHECK_EQ(kirino_demux_probe_time_info(demux.get(), &separate_source, &config), KIRINO_OK);
  CHECK_EQ(kirino_demux_time_info(demux.get(), &time), KIRINO_OK);
  CHECK_EQ(time.reason, KIRINO_TIME_DISCONTINUITY);
  CHECK(!time.media_timeline_discontinuous);
}

static void current_media_regression_survives_independent_probe() {
  fixture::MemorySource playback(bytes("pts_backward.ts"));
  auto demux = open(playback);
  fixture::MemorySource separate(bytes("steady.ts"));
  auto source = separate.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  CHECK_EQ(kirino_demux_probe_time_info(demux.get(), &source, &config), KIRINO_OK);
  KirinoRecordingTimeInfo previous{};
  CHECK_EQ(kirino_demux_time_info(demux.get(), &previous), KIRINO_OK);
  CHECK(!previous.media_timeline_discontinuous);
  bool observed = false;
  KirinoStatus status = KIRINO_OK;
  for (size_t n = 0; n < 10000 && status != KIRINO_END; ++n) {
    KirinoPacket *packet = nullptr;
    status = kirino_demux_next(demux.get(), &packet);
    kirino_packet_release(packet);
    CHECK(status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END);
    KirinoRecordingTimeInfo current{};
    CHECK_EQ(kirino_demux_time_info(demux.get(), &current), KIRINO_OK);
    if (current.media_timeline_discontinuous && !observed) {
      CHECK_GT(current.revision, previous.revision);
      observed = true;
    }
    previous = current;
  }
  std::cout << "current media regression discontinuous=" << previous.media_timeline_discontinuous
            << " probe confidence=" << previous.confidence << std::endl;
  CHECK_EQ(status, KIRINO_END);
  CHECK(observed);
}

static void declared_unobserved_media_does_not_confirm_complete_time() {
  auto data = bytes("first-video.ts");
  auto replacement = fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, {}}, {0x0f, 0x1f0, {}}});
  for (size_t n = 0; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
      continue;
    size_t start = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
    start += packet[start] + 1;
    CHECK_LE(replacement.size(), 188 - start);
    std::fill(packet + start, packet + 188, 255);
    std::copy(replacement.begin(), replacement.end(), packet + start);
  }
  fixture::MemorySource input(std::move(data));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  config.service_id = 1;
  KirinoRecordingTimeInfo result{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &result), KIRINO_OK);
  CHECK(result.complete_input);
  CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!result.duration.valid);
}

static void endpoints_are_estimated_for_vbr() {
  for (auto name : {"duration-vbr.ts", "duration-wrap.ts"}) {
    auto t = probe(name, KIRINO_DURATION_ESTIMATED);
    CHECK(t.duration.valid);
    CHECK(!t.complete_input);
    CHECK(t.known_seek_range);
    CHECK_EQ(t.basis, KIRINO_TIME_BOUNDED_ENDPOINTS);
    CHECK(t.tail_observation.acquisition_epoch != t.head_observation.acquisition_epoch);
    auto seconds = double(t.duration.value) / t.duration.timescale;
    CHECK(seconds > 19.8 && seconds < 20.2);
  }
}

static fixture::Bytes changing_audio(bool added, bool unrelated = false,
                                     const char *name = "duration-vbr.ts") {
  auto original = bytes(name);
  fixture::Bytes result;
  for (size_t n = 0; n + 188 <= original.size(); n += 188) {
    auto *packet = original.data() + n;
    const auto pid = ((packet[1] & 31) << 8) | packet[2];
    const bool second_half = n >= original.size() / 2;
    const bool secondary = second_half == added;
    if (pid == 0x1000 && (packet[1] & 0x40)) {
      std::vector<fixture::Component> tracks{{0x02, 0x100, {}}, {0x0f, 0x101, {}}};
      if (secondary)
        tracks.push_back({0x0f, 0x102, {}});
      auto pmt = fixture::pmt_tracks(1, 0x100, second_half, tracks);
      auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
      result.insert(result.end(), replacement.begin(), replacement.end());
    } else {
      result.insert(result.end(), packet, packet + 188);
      if (pid == 0x101 && secondary) {
        fixture::Bytes copy(packet, packet + 188);
        copy[2] = 0x02;
        if (unrelated && (copy[1] & 0x40)) {
          size_t payload = (copy[3] & 0x20) ? 5 + size_t(copy[4]) : 4;
          CHECK_LE(payload + 14, copy.size());
          auto *t = copy.data() + payload + 9;
          uint64_t pts = (uint64_t(t[0] & 14) << 29) | (uint64_t(t[1]) << 22) |
                         ((t[2] & 254) << 14) | (t[3] << 7) | (t[4] >> 1);
          pts += 120 * 90000;
          t[0] = (t[0] & 0xf1) | ((pts >> 29) & 14);
          t[1] = pts >> 22;
          t[2] = ((pts >> 14) & 254) | 1;
          t[3] = pts >> 7;
          t[4] = ((pts << 1) & 254) | 1;
        }
        result.insert(result.end(), copy.begin(), copy.end());
      }
    }
  }
  return result;
}

static KirinoRecordingTimeInfo probe_bytes(fixture::Bytes data, KirinoStatus expected = KIRINO_OK) {
  fixture::MemorySource input(std::move(data));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  config.service_id = 1;
  KirinoRecordingTimeInfo result{};
  auto before = kirino_test_decoder_entries();
  const auto status = kirino_recording_time_probe(&source, &config, &result);
  auto after = kirino_test_decoder_entries();
  std::cout << "changed roster status=" << status << " confidence=" << result.confidence
            << " reason=" << result.reason
            << " duration=" << double(result.duration.value) / 1000000 << std::endl;
  CHECK_EQ(status, expected);
  CHECK_EQ(after.opens, before.opens);
  CHECK_EQ(after.sends, before.sends);
  CHECK_EQ(after.receives, before.receives);
  CHECK_LE(result.read_bytes, uint64_t(KIRINO_RECORDING_PROBE_BYTES));
  CHECK_LE(result.read_count, uint64_t(KIRINO_RECORDING_PROBE_READS));
  return result;
}

struct TracedProbeSource {
  fixture::MemorySource input;
  std::vector<int64_t> tails;
  KirinoStatus expansion_failure = KIRINO_OK;
  bool block_expansion = false;
  std::mutex mutex;
  std::condition_variable changed;

  explicit TracedProbeSource(fixture::Bytes data) : input(std::move(data)) {}

  KirinoSource source() {
    return {this,
            [](void *p) {
              auto s = static_cast<TracedProbeSource *>(p)->input.source();
              return s.info(s.context);
            },
            [](void *p, uint8_t *out, size_t n) {
              auto &self = *static_cast<TracedProbeSource *>(p);
              if (self.block_expansion && self.tails.size() >= 2) {
                std::unique_lock lock(self.mutex);
                self.changed.wait(lock, [&] { return self.input.cancelled.load(); });
              }
              auto s = self.input.source();
              return s.read(s.context, out, n);
            },
            [](void *p, int64_t offset, KirinoSeekWhence origin) {
              auto &self = *static_cast<TracedProbeSource *>(p);
              if (origin == KIRINO_SEEK_END && offset < 0)
                self.tails.push_back(offset);
              if (self.tails.size() == 2 && self.expansion_failure != KIRINO_OK)
                return KirinoSeekResult{self.expansion_failure, -1};
              auto s = self.input.source();
              return s.seek(s.context, offset, origin);
            },
            [](void *p) {
              auto &self = *static_cast<TracedProbeSource *>(p);
              {
                std::lock_guard lock(self.mutex);
                auto s = self.input.source();
                s.cancel(s.context);
              }
              self.changed.notify_all();
            },
            [](void *p) {
              auto s = static_cast<TracedProbeSource *>(p)->input.source();
              s.retain(s.context);
            },
            [](void *p) {
              auto s = static_cast<TracedProbeSource *>(p)->input.source();
              s.release(s.context);
            }};
  }
};

static void adaptive_tail_starts_at_one_mib() {
  TracedProbeSource input(bytes("duration-vbr.ts"));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.source_consistency_checked = true;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
  CHECK_EQ(input.tails.size(), 1u);
  CHECK_EQ(input.tails[0], -1024 * 1024);
  CHECK_EQ(time.confidence, KIRINO_DURATION_ESTIMATED);
}

static fixture::Bytes adaptive_sparse_fixture(unsigned width,
                                              const char *name = "duration-vbr.ts") {
  auto data = bytes(name);
  const auto tail = ((data.size() - 512 * 1024) / 188) * 188;
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  for (size_t n = tail; n + 188 <= data.size(); n += 188) {
    const auto pid = ((data[n + 1] & 31) << 8) | data[n + 2];
    if (pid == 0 || pid == 0x1000)
      std::copy(null_packet.begin(), null_packet.end(), data.begin() + n);
  }
  fixture::Bytes padding;
  while (padding.size() < 16 * 1024 * 1024)
    padding.insert(padding.end(), null_packet.begin(), null_packet.end());
  data.insert(data.begin() + tail, padding.begin(), padding.end());
  const auto at = ((data.size() - width * 1024 * 1024 + 128 * 1024) / 188) * 188;
  si_test::Input tables;
  tables.add(0, fixture::section(0, 1, 0, {0, 1, 0xf0, 0}));
  tables.add(0x1000, fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, {}}, {0x0f, 0x101, {}}}));
  std::copy(tables.bytes.begin(), tables.bytes.end(), data.begin() + at);
  return data;
}

static void adaptive_tail_expands_for_sparse_pmt() {
  for (unsigned width : {2u, 4u, 8u, 16u}) {
    TracedProbeSource input(adaptive_sparse_fixture(width));
    auto source = input.source();
    KirinoRecordingProbeConfig config{};
    config.service_id = 1;
    config.source_consistency_checked = true;
    KirinoRecordingTimeInfo time{};
    CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
    std::vector<int64_t> expected;
    for (unsigned n = 1; n <= width; n *= 2)
      expected.push_back(-int64_t(n * 1024 * 1024));
    CHECK(input.tails == expected);
    CHECK_EQ(time.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK(time.duration.valid);
    CHECK_GT(time.duration.value, 19 * 1000000);
    CHECK_LE(time.read_bytes, uint64_t(KIRINO_RECORDING_PROBE_BYTES));
    CHECK_LE(time.read_count, uint64_t(KIRINO_RECORDING_PROBE_READS));
    CHECK(time.tail_observation.acquisition_epoch >=
          time.head_observation.acquisition_epoch + expected.size());
  }
}

static void adaptive_limits_are_aggregate() {
  TracedProbeSource input(adaptive_sparse_fixture(16));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.source_consistency_checked = true;
  config.max_bytes = 3 * 1024 * 1024;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_LIMIT);
  CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(time.reason, KIRINO_TIME_BYTE_LIMIT);
  CHECK_LE(time.read_bytes, config.max_bytes);
  CHECK(input.tails.size() <= 2u);
  for (const auto failure : {KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED, KIRINO_IO_ERROR}) {
    TracedProbeSource interrupted(adaptive_sparse_fixture(16));
    interrupted.expansion_failure = failure;
    auto source = interrupted.source();
    config.max_bytes = 0;
    CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), failure);
    CHECK_EQ(interrupted.tails.size(), 2u);
    CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
    CHECK(!time.duration.valid);
  }
}

static void adaptive_retry_preserves_wrapped_timestamp_basis() {
  TracedProbeSource input(adaptive_sparse_fixture(4, "duration-wrap.ts"));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.source_consistency_checked = true;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
  CHECK_EQ(time.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK_GT(time.observed_start.value, INT64_C(90000000000));
  CHECK_GT(time.duration.value, 19 * 1000000);
  CHECK(time.duration.value < 21 * 1000000);
  CHECK((input.tails == std::vector<int64_t>{-1024 * 1024, -2 * 1024 * 1024, -4 * 1024 * 1024}));
}

static void adaptive_read_and_deadline_limits_are_aggregate() {
  for (bool deadline : {false, true}) {
    TracedProbeSource input(adaptive_sparse_fixture(16));
    input.block_expansion = deadline;
    auto source = input.source();
    KirinoRecordingProbeConfig config{};
    config.service_id = 1;
    config.source_consistency_checked = true;
    config.max_reads = deadline ? 0 : 160;
    config.max_milliseconds = deadline ? 1000 : 0;
    KirinoRecordingTimeInfo time{};
    const auto started = std::chrono::steady_clock::now();
    CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_LIMIT);
    CHECK_EQ(time.reason, deadline ? KIRINO_TIME_DEADLINE : KIRINO_TIME_READ_LIMIT);
    CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
    CHECK(input.tails.size() > 1);
    if (deadline)
      CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
    else
      CHECK_EQ(time.read_count, 160u);
    CHECK_EQ(input.input.references, 1);
  }
}

static void adaptive_observed_discontinuity_is_not_retried_away() {
  auto data = bytes("duration-vbr.ts");
  for (size_t n = ((data.size() / 2) / 188) * 188; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
      continue;
    const auto pmt = fixture::pmt_tracks(1, 0x101, 1, {{0x02, 0x100, {}}, {0x0f, 0x101, {}}});
    const auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
    std::copy(replacement.begin(), replacement.end(), packet);
  }
  TracedProbeSource input(std::move(data));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.source_consistency_checked = true;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
  CHECK_EQ(time.reason, KIRINO_TIME_DISCONTINUITY);
  CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(input.tails.size(), 1u);
}

static void partial_roster_evidence_is_local_to_attempt() {
  fixture::MemorySource input(bytes("steady.ts"));
  auto source = input.source();
  KirinoDemuxConfig config{};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  const auto create = [&] {
    Demux demux(new KirinoDemux(source, &config), kirino_demux_destroy);
    demux->timing_inspection = true;
    demux->catalog_inspection = false;
    CHECK_EQ(demux->initialize(), KIRINO_OK);
    return demux;
  };
  auto demux = create();
  fixture::Bytes descriptors{0x80, 170};
  descriptors.resize(172);
  si_test::Input partial;
  partial.add(0x1000, fixture::pmt_tracks(1, 0x100, 1, {{0x0f, 0x200, descriptors}}));
  CHECK_EQ(partial.bytes.size(), 2 * 188u);
  CHECK_EQ(kirino_analysis_feed(demux->analysis.get(), partial.bytes.data(), 188,
                                demux->analysis->ts()->next_offset),
           KIRINO_OK);
  auto *program = demux->format->programs[0];
  auto *added = avformat_new_stream(demux->format, nullptr);
  CHECK(added);
  added->id = 0x200;
  added->time_base = {1, 90000};
  added->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
  added->codecpar->codec_id = AV_CODEC_ID_AAC;
  program->nb_stream_indexes = 0;
  program->pmt_version = 1;
  av_program_add_stream_index(demux->format, program->id, added->index);
  AVPacket packet{};
  packet.stream_index = added->index;
  packet.pts = packet.dts = 90000;
  packet.duration = 1920;
  packet.pos = int64_t(demux->analysis->ts()->next_offset);
  demux->observe_timing(packet);
  CHECK_EQ(demux->endpoint_failure, KirinoDemux::EndpointFailureEvidence::incomplete_roster);
  demux.reset();
  input.position = 0;
  demux = create();
  CHECK_EQ(demux->endpoint_failure, KirinoDemux::EndpointFailureEvidence::none);
  KirinoStatus status = KIRINO_OK;
  while (status == KIRINO_OK)
    status = demux->read_header_packet();
  CHECK_EQ(status, KIRINO_END);
  CHECK_EQ(demux->recording_time_info().confidence, KIRINO_DURATION_CONFIRMED);
}

static void secondary_audio_changes_preserve_estimated_duration() {
  for (bool added : {false, true}) {
    auto result = probe_bytes(changing_audio(added, added));
    CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK(result.known_seek_range);
    CHECK(result.duration.valid);
    const auto seconds = double(result.duration.value) / result.duration.timescale;
    CHECK(seconds > 19.8 && seconds < 20.2);
  }
}

static void tail_starting_with_shifted_secondary_audio_preserves_duration() {
  auto data = changing_audio(true, true);
  CHECK_GT(data.size(), size_t(KIRINO_RECORDING_INITIAL_TAIL_BYTES));
  const auto tail = ((data.size() - KIRINO_RECORDING_INITIAL_TAIL_BYTES + 187) / 188) * 188;
  si_test::Input prefix;
  prefix.add(0, fixture::section(0, 1, 0, {0, 1, 0xf0, 0}));
  prefix.add(0x1000, fixture::pmt_tracks(
                         1, 0x100, 1, {{0x02, 0x100, {}}, {0x0f, 0x101, {}}, {0x0f, 0x102, {}}}));
  // Start the tail probe with tables and one complete secondary audio PES.
  size_t next_pes = tail;
  bool started = false;
  for (size_t n = tail; n + 188 <= data.size(); n += 188) {
    const auto pid = ((data[n + 1] & 31) << 8) | data[n + 2];
    if (pid != 0x102)
      continue;
    if (data[n + 1] & 0x40) {
      if (started) {
        next_pes = n;
        break;
      }
      started = true;
    }
    if (started)
      prefix.bytes.insert(prefix.bytes.end(), data.begin() + n, data.begin() + n + 188);
  }
  CHECK_LE(prefix.bytes.size(), next_pes - tail);
  std::copy(prefix.bytes.begin(), prefix.bytes.end(), data.begin() + tail);
  const auto padding = si_test::packet(0x1fff, 0, false, {});
  for (size_t n = tail + prefix.bytes.size(); n < next_pes; n += 188)
    std::copy(padding.begin(), padding.end(), data.begin() + n);

  const auto result = probe_bytes(std::move(data));
  CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(result.known_seek_range);
  CHECK(result.duration.valid);
  const auto seconds = double(result.duration.value) / result.duration.timescale;
  CHECK(seconds > 19.8 && seconds < 20.2);
}

static void tail_pmt_before_pat_needs_no_playback_catalog() {
  auto data = bytes("duration-vbr.ts");
  const auto tail = ((data.size() - 256 * 1024 + 187) / 188) * 188;
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  for (size_t n = tail; n + 188 <= data.size(); n += 188) {
    const auto pid = ((data[n + 1] & 31) << 8) | data[n + 2];
    if (pid == 0 || pid == 0x1000)
      std::copy(null_packet.begin(), null_packet.end(), data.begin() + n);
  }
  fixture::Bytes descriptors{0x80, 170};
  descriptors.resize(172, 0);
  si_test::Input tables;
  tables.add(0x1000,
             fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, descriptors}, {0x0f, 0x101, {}}}));
  CHECK_GT(tables.bytes.size(), 188u);
  tables.add(0, fixture::section(0, 1, 0, {0, 1, 0xf0, 0}));
  std::copy(tables.bytes.begin(), tables.bytes.end(), data.begin() + tail);
  auto result = probe_bytes(std::move(data));
  CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(result.known_seek_range);
  const auto seconds = double(result.duration.value) / result.duration.timescale;
  CHECK(seconds > 19.8 && seconds < 20.2);
}

static void sparse_tail_tables_need_the_larger_bounded_window() {
  auto data = bytes("duration-vbr.ts");
  const auto tail = ((data.size() - 512 * 1024) / 188) * 188;
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  for (size_t n = tail; n + 188 <= data.size(); n += 188) {
    const auto pid = ((data[n + 1] & 31) << 8) | data[n + 2];
    if (pid == 0 || pid == 0x1000)
      std::copy(null_packet.begin(), null_packet.end(), data.begin() + n);
  }
  // Keep the last endpoint independent from the initial tables even with the
  // full ARIB acquisition window. Null packets do not fabricate media time.
  fixture::Bytes padding;
  while (padding.size() < 32 * 1024 * 1024)
    padding.insert(padding.end(), null_packet.begin(), null_packet.end());
  data.insert(data.begin() + tail, padding.begin(), padding.end());
  auto missing = probe_bytes(data, KIRINO_INVALID_DATA);
  CHECK_EQ(missing.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(missing.reason, KIRINO_TIME_NO_TIMESTAMPS);
  fixture::Bytes descriptors{0x80, 170};
  descriptors.resize(172, 0);
  si_test::Input pmt;
  pmt.add(0x1000,
          fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, descriptors}, {0x0f, 0x101, {}}}));
  CHECK_EQ(pmt.bytes.size(), 2 * 188u);
  auto place = [&](size_t distance, std::span<const uint8_t> packet) {
    const auto offset = ((data.size() - distance) / 188) * 188;
    std::copy(packet.begin(), packet.end(), data.begin() + offset);
  };
  const auto pat = fixture::section(0, 1, 0, {0, 1, 0xf0, 0});
  place(8 * 1024 * 1024, si_test::packet(0, 0, true, pat));
  place(100 * 1024, si_test::packet(0, 1, true, pat));
  place(3 * 1024 * 1024, std::span(pmt.bytes).first(188));
  place(20 * 1024, std::span(pmt.bytes).last(188));
  auto result = probe_bytes(std::move(data));
  CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(result.duration.valid);
  CHECK(result.observed_end_offset > tail + 500 * 1024);
  const auto seconds = double(result.duration.value) / result.duration.timescale;
  CHECK(seconds > 19.8 && seconds < 20.2);
}

static void overlapping_tail_accepts_audio_before_late_video() {
  auto data = bytes("duration-vbr.ts");
  bool video_started = false;
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  for (size_t n = 0; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x100)
      continue;
    const size_t payload = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
    if ((packet[1] & 0x40) && payload + 14 <= 188 && (packet[payload + 7] & 0x80)) {
      const auto *t = packet + payload + 9;
      const uint64_t pts = (uint64_t(t[0] & 14) << 29) | (uint64_t(t[1]) << 22) |
                           (uint64_t(t[2] & 254) << 14) | (uint64_t(t[3]) << 7) | (t[4] >> 1);
      video_started |= pts >= 3 * 90000;
    }
    if (!video_started)
      std::copy(null_packet.begin(), null_packet.end(), packet);
  }
  CHECK(video_started);
  const auto result = probe_bytes(std::move(data));
  CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(std::abs(double(result.duration.value) / result.duration.timescale - 20.032) < 0.1);
}

static void dense_tail_reaches_parsed_eof_with_all_packet_framings() {
  fixture::Bytes data;
  const auto pat = fixture::section(0, 1, 0, {0, 1, 0xf0, 0});
  const auto pmt = fixture::pmt_tracks(1, 0x101, 0, {{0x0f, 0x101, {}}});
  for (uint64_t n = 0; n < 7000; ++n) {
    if (n % 20 == 0) {
      for (auto packet :
           {si_test::packet(0, n / 20, true, pat), si_test::packet(0x1000, n / 20, true, pmt)})
        data.insert(data.end(), packet.begin(), packet.end());
    }
    const auto pts = n * 1920;
    fixture::Bytes payload{0,
                           0,
                           1,
                           0xc0,
                           0,
                           18,
                           0x80,
                           0x80,
                           5,
                           uint8_t(0x21 | ((pts >> 29) & 14)),
                           uint8_t(pts >> 22),
                           uint8_t(((pts >> 14) & 254) | 1),
                           uint8_t(pts >> 7),
                           uint8_t((pts << 1) | 1),
                           0xff,
                           0xf1,
                           0x4c,
                           0x80,
                           1,
                           0x5f,
                           0xfc,
                           0,
                           0,
                           0};
    auto packet = si_test::packet(0x101, n, false, payload);
    packet[1] |= 0x40; // PES starts directly, without the PSI pointer byte.
    data.insert(data.end(), packet.begin(), packet.end());
  }
  CHECK_GT(data.size(), size_t(KIRINO_RECORDING_COMPLETE_BYTES));
  for (size_t stride : {188, 192, 204}) {
    auto wrapped = si_test::wrap(data, stride);
    const auto length = wrapped.size();
    const auto result = probe_bytes(std::move(wrapped));
    CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK_EQ(result.observed_end_offset, length);
    CHECK(std::abs(double(result.duration.value) / result.duration.timescale -
                   7000.0 * 1024 / 48000) < 0.001);
  }
}

static void playback_roster_change_retains_probed_range() {
  auto data = changing_audio(false);
  fixture::MemorySource playback(data);
  auto demux = open(playback);
  fixture::MemorySource separate(std::move(data));
  auto source = separate.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  CHECK_EQ(kirino_demux_probe_time_info(demux.get(), &source, &config), KIRINO_OK);
  KirinoRecordingTimeInfo initial{};
  CHECK_EQ(kirino_demux_time_info(demux.get(), &initial), KIRINO_OK);
  CHECK_EQ(initial.confidence, KIRINO_DURATION_ESTIMATED);
  KirinoStatus status = KIRINO_OK;
  for (size_t n = 0; n < 10000 && status != KIRINO_END; ++n) {
    KirinoPacket *packet = nullptr;
    status = kirino_demux_next(demux.get(), &packet);
    kirino_packet_release(packet);
    CHECK(status == KIRINO_OK || status == KIRINO_AGAIN || status == KIRINO_END);
    KirinoRecordingTimeInfo current{};
    CHECK_EQ(kirino_demux_time_info(demux.get(), &current), KIRINO_OK);
    CHECK_EQ(current.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK(current.known_seek_range);
    CHECK_EQ(current.observed_start.value, initial.observed_start.value);
    CHECK_EQ(current.observed_end.value, initial.observed_end.value);
  }
  CHECK_EQ(status, KIRINO_END);
  CHECK(demux->timing.membership_changed);
}

static void changing_complete_roster_is_estimated() {
  for (bool readded : {false, true}) {
    auto data = changing_audio(false, false, "steady.ts");
    if (readded) {
      const auto pmt = fixture::pmt_tracks(
          1, 0x100, 2, {{0x02, 0x100, {}}, {0x0f, 0x101, {}}, {0x0f, 0x102, {}}});
      for (size_t n = ((data.size() * 3 / 4) / 188) * 188; n + 188 <= data.size(); n += 188) {
        auto *packet = data.data() + n;
        if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000)
          continue;
        const auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
        std::copy(replacement.begin(), replacement.end(), packet);
      }
    }
    auto result = probe_bytes(std::move(data));
    CHECK(result.complete_input);
    CHECK_EQ(result.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK(result.duration.valid);
    CHECK(result.duration.value > 3900000 && result.duration.value < 4100000);
  }
  auto unrelated = probe_bytes(changing_audio(true, true, "steady.ts"));
  CHECK_EQ(unrelated.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(unrelated.duration.value > 3900000 && unrelated.duration.value < 4100000);
  for (const auto name : {"pmt_add_audio.ts", "pmt_remove_audio.ts"})
    CHECK(probe(name, KIRINO_DURATION_ESTIMATED).complete_input);
}

static void roster_change_preserves_head_and_requires_new_survivor_timestamp() {
  fixture::MemorySource input(bytes("steady.ts"));
  auto source = input.source();
  KirinoDemuxConfig config{};
  config.inspection = KIRINO_INSPECTION_HEADERS_ONLY;
  config.selection = {KIRINO_SERVICE_TS, {.ts_service_id = 1}};
  Demux demux(new KirinoDemux(source, &config), kirino_demux_destroy);
  demux->timing_inspection = true;
  demux->catalog_inspection = false;
  CHECK_EQ(demux->initialize(), KIRINO_OK);
  KirinoStatus status = KIRINO_OK;
  for (size_t n = 0; n < 10000 && status != KIRINO_END; ++n) {
    status = demux->read_header_packet();
    CHECK(status == KIRINO_OK || status == KIRINO_END);
  }
  CHECK_EQ(status, KIRINO_END);
  const auto initial = demux->recording_time_info();
  CHECK_EQ(initial.confidence, KIRINO_DURATION_CONFIRMED);
  auto *program = demux->format->programs[0];
  auto *added = avformat_new_stream(demux->format, nullptr);
  CHECK(added);
  added->id = 0x102;
  added->time_base = {1, 90000};
  added->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
  added->codecpar->codec_id = AV_CODEC_ID_AAC;
  av_program_add_stream_index(demux->format, program->id, added->index);
  AVPacket packet{};
  packet.stream_index = added->index;
  packet.pts = packet.dts = -90000;
  packet.duration = 1920;
  demux->observe_timing(packet);
  const auto missing_survivor = demux->recording_time_info();
  std::cout << "changed roster earlier clock first=" << missing_survivor.observed_start.value
            << " expected=" << initial.observed_start.value << std::endl;
  CHECK_EQ(missing_survivor.observed_start.value, initial.observed_start.value);
  CHECK_EQ(missing_survivor.confidence, KIRINO_DURATION_UNKNOWN);
  packet.stream_index = program->stream_index[0];
  packet.pts = packet.dts = 5 * 90000;
  packet.duration = 3003;
  demux->observe_timing(packet);
  const auto observed_survivor = demux->recording_time_info();
  CHECK_EQ(observed_survivor.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK_EQ(observed_survivor.observed_start.value, initial.observed_start.value);
  CHECK_EQ(observed_survivor.observed_end.value, 5033367);
  CHECK_EQ(observed_survivor.duration.value, 5033367 - initial.observed_start.value);
}

static void complete_roster_requires_one_observed_survivor() {
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  for (bool readded : {false, true}) {
    const auto original = bytes("steady.ts");
    fixture::Bytes data;
    for (size_t n = 0; n + 188 <= original.size(); n += 188) {
      fixture::Bytes packet(original.begin() + n, original.begin() + n + 188);
      const auto pid = ((packet[1] & 31) << 8) | packet[2];
      const auto phase = std::min<size_t>(2, n * 3 / original.size());
      if (pid == 0x1000 && (packet[1] & 0x40)) {
        std::vector<fixture::Component> tracks;
        if (!phase || (phase == 2 && readded))
          tracks.push_back({0x02, 0x100, {}});
        if (phase < 2)
          tracks.push_back({0x0f, 0x101, {}});
        if (phase > 0)
          tracks.push_back({0x0f, 0x102, {}});
        packet = si_test::packet(0x1000, packet[3] & 15, true,
                                 fixture::pmt_tracks(1, 0x100, phase, tracks));
      } else if (pid == 0x100 && (phase == 1 || (phase == 2 && !readded))) {
        packet = null_packet;
      } else if (pid == 0x101 && phase == 2) {
        packet[2] = 0x02;
      }
      data.insert(data.end(), packet.begin(), packet.end());
      if (pid == 0x101 && phase == 1) {
        packet[2] = 0x02;
        data.insert(data.end(), packet.begin(), packet.end());
      }
    }
    const auto result = probe_bytes(std::move(data));
    CHECK(result.complete_input);
    CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
    CHECK(!result.duration.valid);
    CHECK(!result.media_timeline_discontinuous);
  }
  {
    auto data = bytes("steady.ts");
    for (size_t n = 0; n + 188 <= data.size(); n += 188) {
      auto *packet = data.data() + n;
      const auto pid = ((packet[1] & 31) << 8) | packet[2];
      const bool tail = n >= data.size() / 2;
      if (pid == 0x1000 && (packet[1] & 0x40)) {
        const uint16_t audio = tail ? 0x201 : 0x101;
        const auto pmt =
            fixture::pmt_tracks(1, 0x100, tail, {{0x02, 0x100, {}}, {0x0f, audio, {}}});
        const auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
        std::copy(replacement.begin(), replacement.end(), packet);
      } else if (pid == 0x100 && !tail) {
        std::copy(null_packet.begin(), null_packet.end(), packet);
      } else if (pid == 0x101 && tail) {
        packet[1] = (packet[1] & 0xe0) | 2;
      }
    }
    const auto result = probe_bytes(std::move(data));
    CHECK(result.complete_input);
    CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
    CHECK(!result.duration.valid);
    CHECK(!result.media_timeline_discontinuous);
  }
  const auto regression = probe_bytes(changing_audio(false, false, "pts_backward.ts"));
  CHECK(regression.complete_input);
  CHECK_EQ(regression.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(regression.media_timeline_discontinuous);
}

static void incompatible_or_unobserved_endpoints_stay_unknown() {
  for (const auto name : {"duration-vbr.ts", "steady.ts"}) {
    enum class Change { disjoint, pcr, unobserved, codec };
    for (const auto change : {Change::disjoint, Change::pcr, Change::unobserved, Change::codec}) {
      auto data = bytes(name);
      const bool replace = change == Change::disjoint || change == Change::unobserved;
      for (size_t n = 0; n + 188 <= data.size(); n += 188) {
        auto *packet = data.data() + n;
        const auto pid = ((packet[1] & 31) << 8) | packet[2];
        const bool tail = n >= data.size() / 2;
        if (pid == 0x1000 && (packet[1] & 0x40)) {
          const uint16_t video = tail && replace ? 0x200 : 0x100;
          const uint16_t audio = tail && replace ? 0x201 : 0x101;
          const uint8_t audio_type = tail && change == Change::codec ? 0x03 : 0x0f;
          std::vector<fixture::Component> tracks{{0x02, video, {}}, {audio_type, audio, {}}};
          if (change == Change::unobserved)
            tracks.push_back({0x0f, 0x1f0, {}});
          auto pmt =
              fixture::pmt_tracks(1, tail && change == Change::pcr ? 0x101 : 0x100, tail, tracks);
          auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
          std::copy(replacement.begin(), replacement.end(), packet);
        } else if (tail && replace && (pid == 0x100 || pid == 0x101)) {
          packet[1] = (packet[1] & 0xe0) | 2;
        }
      }
      const auto result = probe_bytes(std::move(data));
      CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
      CHECK(!result.duration.valid);
      CHECK(!result.known_seek_range);
    }
  }
}

static void shift_timestamps(fixture::Bytes &data, uint64_t ticks) {
  for (size_t n = 0; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    const auto pid = ((packet[1] & 31) << 8) | packet[2];
    if (pid != 0x100 && pid != 0x101)
      continue;
    if ((packet[3] & 0x20) && packet[4] >= 7 && (packet[5] & 0x10)) {
      auto *p = packet + 6;
      uint64_t pcr = (uint64_t(p[0]) << 25) | (uint64_t(p[1]) << 17) | (uint64_t(p[2]) << 9) |
                     (uint64_t(p[3]) << 1) | (p[4] >> 7);
      pcr = (pcr + ticks) & ((uint64_t(1) << 33) - 1);
      p[0] = pcr >> 25;
      p[1] = pcr >> 17;
      p[2] = pcr >> 9;
      p[3] = pcr >> 1;
      p[4] = (p[4] & 127) | ((pcr & 1) << 7);
    }
    const size_t payload = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
    if (!(packet[1] & 0x40) || payload + 14 > 188 || !(packet[payload + 7] & 0x80))
      continue;
    auto *pes = packet + payload;
    for (size_t i = 9; i < ((pes[7] & 0x40) ? 19u : 14u); i += 5) {
      auto *t = pes + i;
      uint64_t pts = (uint64_t(t[0] & 14) << 29) | (uint64_t(t[1]) << 22) |
                     (uint64_t(t[2] & 254) << 14) | (uint64_t(t[3]) << 7) | (t[4] >> 1);
      pts = (pts + ticks) & ((uint64_t(1) << 33) - 1);
      t[0] = (t[0] & 0xf1) | ((pts >> 29) & 14);
      t[1] = pts >> 22;
      t[2] = ((pts >> 14) & 254) | 1;
      t[3] = pts >> 7;
      t[4] = (pts << 1) | 1;
    }
  }
}

static void probes_preserve_duration_near_pts_wrap() {
  struct Case {
    const char *fixture;
    uint64_t ticks_before_wrap;
    KirinoDurationConfidence confidence;
    int64_t duration_us;
  };

  const Case cases[] = {
      {"steady.ts", 2'000, KIRINO_DURATION_CONFIRMED, 4'032'000},
      {"duration-vbr.ts", 2'000, KIRINO_DURATION_ESTIMATED, 20'032'000},
      {"duration-vbr.ts", 19 * 90'000, KIRINO_DURATION_ESTIMATED, 20'032'000},
      {"duration-vbr.ts", 30 * 90'000, KIRINO_DURATION_ESTIMATED, 20'032'000},
  };
  for (const auto &test : cases) {
    auto data = bytes(test.fixture);
    shift_timestamps(data, (UINT64_C(1) << 33) - test.ticks_before_wrap);
    const auto result = probe_bytes(std::move(data));
    CHECK_EQ(result.confidence, test.confidence);
    CHECK(result.duration.valid);
    CHECK_LE(std::llabs(result.duration.value - test.duration_us), 100'000);
  }
}

static void disjoint_endpoints_reject_a_monotonic_earlier_tail(bool descriptor_conflict = false) {
  auto head = bytes("steady.ts");
  auto tail = head;
  if (descriptor_conflict) {
    for (size_t n = ((tail.size() / 2) / 188) * 188; n + 188 <= tail.size(); n += 188) {
      auto *packet = tail.data() + n;
      if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
        continue;
      const auto pmt =
          fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, {0x80, 1, 0}}, {0x0f, 0x101, {}}});
      const auto replacement = si_test::packet(0x1000, packet[3] & 15, true, pmt);
      std::copy(replacement.begin(), replacement.end(), packet);
    }
  }
  shift_timestamps(head, 120 * 90000);
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  const auto padding_end = head.size() + 32 * 1024 * 1024;
  while (head.size() < padding_end)
    head.insert(head.end(), null_packet.begin(), null_packet.end());
  head.insert(head.end(), tail.begin(), tail.end());
  TracedProbeSource input(std::move(head));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.source_consistency_checked = true;
  config.service_id = 1;
  KirinoRecordingTimeInfo result{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &result), KIRINO_OK);
  CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(result.reason, KIRINO_TIME_DISCONTINUITY);
  CHECK(!result.duration.valid);
  CHECK_EQ(input.tails.size(), 1u);
}

static KirinoRecordingTimeInfo endpoints_starting_at(uint64_t start, uint64_t distance) {
  constexpr uint64_t modulus = uint64_t(1) << 33;
  auto head = bytes("steady.ts");
  auto tail = head;
  shift_timestamps(head, start);
  shift_timestamps(tail, (start + distance) % modulus);
  const auto null_packet = si_test::packet(0x1fff, 0, false, {});
  const auto padding_end = head.size() + 32 * 1024 * 1024;
  while (head.size() < padding_end)
    head.insert(head.end(), null_packet.begin(), null_packet.end());
  head.insert(head.end(), tail.begin(), tail.end());
  return probe_bytes(std::move(head));
}

static void endpoints_spanning_a_wrap_keep_their_duration() {
  constexpr uint64_t modulus = uint64_t(1) << 33;
  const auto wrapped = endpoints_starting_at(modulus - 1000 * 90000, 1800 * 90000);
  const auto plain = endpoints_starting_at(1000 * 90000, 1800 * 90000);
  CHECK_EQ(plain.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK_EQ(wrapped.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK_EQ(wrapped.basis, KIRINO_TIME_BOUNDED_ENDPOINTS);
  CHECK(wrapped.known_seek_range);
  CHECK_LE(std::llabs(wrapped.duration.value - plain.duration.value), 1);
}

static void continuing_member_regression_is_not_hidden_by_other_tracks() {
  auto data = changing_audio(false);
  for (size_t n = ((data.size() / 2) / 188) * 188; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x100 || !(packet[1] & 0x40))
      continue;
    const size_t payload = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
    CHECK_LE(payload + 19, 188u);
    auto *pes = packet + payload;
    CHECK(pes[7] & 0x80);
    for (size_t t = 9; t < ((pes[7] & 0x40) ? 19u : 14u); t += 5) {
      pes[t] &= 0xf1;
      pes[t + 1] = pes[t + 3] = 0;
      pes[t + 2] = pes[t + 4] = 1;
    }
  }
  const auto result = probe_bytes(std::move(data));
  CHECK_EQ(result.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!result.duration.valid);
  CHECK(!result.known_seek_range);
}

static void seeking_preserves_estimated_recording_range() {
  fixture::MemorySource playback(bytes("duration-vbr.ts"));
  auto demux = open(playback);
  fixture::MemorySource separate(bytes("duration-vbr.ts"));
  auto source = separate.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.source_consistency_checked = true;
  CHECK_EQ(kirino_demux_probe_time_info(demux.get(), &source, &config), KIRINO_OK);
  KirinoRecordingTimeInfo initial{};
  CHECK_EQ(kirino_demux_time_info(demux.get(), &initial), KIRINO_OK);
  CHECK_EQ(initial.confidence, KIRINO_DURATION_ESTIMATED);
  CHECK(initial.known_seek_range);
  CHECK_GT(initial.observed_start.value, 0);
  auto read_packets = [&] {
    for (int i = 0; i < 64; ++i) {
      KirinoPacket *packet = nullptr;
      CHECK_EQ(kirino_demux_next(demux.get(), &packet), KIRINO_OK);
      kirino_packet_release(packet);
    }
  };
  read_packets();
  auto previous_position = double(initial.observed_start.value) / initial.observed_start.timescale;
  for (int seconds : {12, 2}) {
    auto target = initial.observed_start;
    target.value += int64_t(seconds) * target.timescale;
    KirinoTime actual{};
    CHECK_EQ(kirino_demux_seek(demux.get(), target, &actual), KIRINO_OK);
    CHECK(actual.valid);
    auto position = double(actual.value) / actual.timescale;
    CHECK(seconds == 12 ? position > previous_position : position < previous_position);
    previous_position = position;
    read_packets();
    KirinoRecordingTimeInfo after{};
    CHECK_EQ(kirino_demux_time_info(demux.get(), &after), KIRINO_OK);
    std::cout << "seek " << seconds << "s: actual=" << position
              << " confidence=" << after.confidence << " known_range=" << after.known_seek_range
              << " reason=" << after.reason << std::endl;
    CHECK_EQ(after.confidence, KIRINO_DURATION_ESTIMATED);
    CHECK(after.known_seek_range);
    CHECK_EQ(after.observed_start.value, initial.observed_start.value);
    CHECK_EQ(after.observed_end.value, initial.observed_end.value);
    CHECK_EQ(after.duration.value, initial.duration.value);
    CHECK(!after.complete_input);
    CHECK(!after.media_timeline_discontinuous);
  }
}

static void budget_and_unverified_input_do_not_make_time() {
  fixture::MemorySource input(bytes("duration-vbr.ts"));
  auto source = input.source();
  KirinoRecordingProbeConfig c{};
  c.service_id = 1;
  c.source_consistency_checked = true;
  c.max_bytes = 32768;
  c.max_reads = 2;
  KirinoRecordingTimeInfo t{};
  auto status = kirino_recording_time_probe(&source, &c, &t);
  CHECK(status == KIRINO_OK || status == KIRINO_LIMIT);
  CHECK_LE(t.read_bytes, 32768u);
  CHECK_LE(t.read_count, 2u);
  CHECK_EQ(t.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK(!t.duration.valid);
  fixture::MemorySource unverified(bytes("duration-vbr.ts"));
  auto other = unverified.source();
  c = {};
  CHECK_EQ(kirino_recording_time_probe(&other, &c, &t), KIRINO_UNSUPPORTED);
  CHECK_EQ(unverified.read_calls, 0u);
  CHECK(!t.duration.valid);
  CHECK_EQ(t.reason, KIRINO_TIME_UNVERIFIED_INPUT);
  fixture::MemorySource not_seekable(bytes("duration-vbr.ts"));
  not_seekable.seekable = false;
  other = not_seekable.source();
  c.source_consistency_checked = true;
  (void)kirino_recording_time_probe(&other, &c, &t);
  CHECK_EQ(not_seekable.seek_calls, 0u);
  CHECK(!t.duration.valid);
}

static void independent_probe_preserves_playback_observation() {
  fixture::MemorySource playback(bytes("steady.ts"));
  auto d = open(playback);
  auto position = playback.position;
  KirinoAcquisitionSummary before{}, after{};
  kirino_demux_query_analysis(d.get(), &before);
  fixture::MemorySource separate(bytes("steady.ts"));
  auto source = separate.source();
  KirinoRecordingProbeConfig c{};
  c.source_consistency_checked = true;
  c.service_id = 1;
  CHECK_EQ(kirino_demux_probe_time_info(d.get(), &source, &c), KIRINO_OK);
  kirino_demux_query_analysis(d.get(), &after);
  CHECK_EQ(playback.position, position);
  CHECK_EQ(before.observation.source.value, after.observation.source.value);
  CHECK_EQ(before.observation.acquisition_epoch, after.observation.acquisition_epoch);
  CHECK_EQ(before.content_revision, after.content_revision);
  CHECK_EQ(before.state_revision, after.state_revision);
  KirinoRecordingTimeInfo t{};
  kirino_demux_time_info(d.get(), &t);
  CHECK_EQ(t.source.value, before.observation.source.value);
  CHECK_EQ(t.confidence, KIRINO_DURATION_CONFIRMED);
}

static void adts_boundaries_preserve_unknown_headers() {
  using kirino::demux::inspect_adts;
  std::array<uint8_t, 10> frame{0xff, 0xf1, 0x4c, 0x80, 1, 0x5f, 0xfc, 0, 0, 0};
  auto good = inspect_adts(frame);
  CHECK(good);
  CHECK_EQ(good->sample_rate, 48000u);
  CHECK_EQ(good->samples, 1024u);
  for (size_t n = 0; n < frame.size(); ++n)
    CHECK(!inspect_adts(std::span(frame).first(n)));
  frame[1] = 0xf0; // CRC bytes must be present even though the fixed header is
                   // seven bytes.
  CHECK(inspect_adts(frame));
  CHECK(!inspect_adts(std::span(frame).first(7)));
  CHECK(!inspect_adts(std::span(frame).first(9)));
  frame[6] |= 1;
  CHECK(!inspect_adts(frame)); // Unsupported protected multiblock layout.
  frame[6] = 0xfc;
  frame[1] = 0xf1;
  frame[3] = 0;
  good = inspect_adts(frame);
  CHECK(good);
  CHECK_EQ(good->channel_config, 0u);
  frame[2] = 0x7c;
  CHECK(!inspect_adts(frame));
}

struct BlockingProbeSource {
  std::mutex mutex;
  std::condition_variable changed;
  bool entered = false, cancelled = false;
  std::atomic<int> references{1};

  KirinoSource source() {
    return {this,
            [](void *) { return KirinoSourceInfo{true, true, true, 65536}; },
            [](void *p, uint8_t *, size_t) {
              auto &s = *static_cast<BlockingProbeSource *>(p);
              std::unique_lock lock(s.mutex);
              s.entered = true;
              s.changed.notify_all();
              s.changed.wait(lock, [&] { return s.cancelled; });
              return KirinoReadResult{KIRINO_CANCELLED, 0, 0};
            },
            [](void *, int64_t offset, KirinoSeekWhence) {
              return KirinoSeekResult{KIRINO_OK, offset};
            },
            [](void *p) {
              auto &s = *static_cast<BlockingProbeSource *>(p);
              std::lock_guard lock(s.mutex);
              s.cancelled = true;
              s.changed.notify_all();
            },
            [](void *p) { ++static_cast<BlockingProbeSource *>(p)->references; },
            [](void *p) { --static_cast<BlockingProbeSource *>(p)->references; }};
  }
};

static void deadline_cancel_and_changed_identity() {
  for (bool deadline : {false, true}) {
    BlockingProbeSource input;
    auto source = input.source();
    KirinoRecordingProbeConfig c{};
    c.source_consistency_checked = true;
    c.max_milliseconds = deadline ? 50 : 1000;
    KirinoRecordingTimeInfo value{};
    auto started = std::chrono::steady_clock::now();
    auto task = std::async(std::launch::async,
                           [&] { return kirino_recording_time_probe(&source, &c, &value); });
    {
      std::unique_lock lock(input.mutex);
      CHECK(input.changed.wait_for(lock, std::chrono::seconds(1), [&] { return input.entered; }));
    }
    if (!deadline)
      source.cancel(source.context);
    CHECK_EQ(task.get(), deadline ? KIRINO_LIMIT : KIRINO_CANCELLED);
    CHECK_EQ(value.reason, deadline ? KIRINO_TIME_DEADLINE : KIRINO_TIME_CANCELLED);
    CHECK(!value.duration.valid);
    CHECK_EQ(input.references, 1);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
  }
  fixture::MemorySource main(bytes("steady.ts"));
  auto d = open(main);
  fixture::MemorySource other(bytes("steady.ts"));
  auto source = other.source();
  source.read = [](void *, uint8_t *, size_t) {
    return KirinoReadResult{KIRINO_SOURCE_CHANGED, 0, 0};
  };
  KirinoRecordingProbeConfig c{};
  c.source_consistency_checked = true;
  CHECK_EQ(kirino_demux_probe_time_info(d.get(), &source, &c), KIRINO_SOURCE_CHANGED);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(d.get(), &packet), KIRINO_SOURCE_CHANGED);
  CHECK(!packet);
  KirinoRecordingTimeInfo changed{};
  CHECK_EQ(kirino_demux_time_info(d.get(), &changed), KIRINO_OK);
  CHECK(changed.media_timeline_discontinuous);
}

int main() {
  try {
    positive_control();
    const auto before_adaptive = kirino_test_decoder_entries();
    adaptive_tail_starts_at_one_mib();
    adaptive_tail_expands_for_sparse_pmt();
    adaptive_limits_are_aggregate();
    adaptive_observed_discontinuity_is_not_retried_away();
    partial_roster_evidence_is_local_to_attempt();
    adaptive_retry_preserves_wrapped_timestamp_basis();
    adaptive_read_and_deadline_limits_are_aggregate();
    const auto after_adaptive = kirino_test_decoder_entries();
    CHECK_EQ(before_adaptive.opens, after_adaptive.opens);
    CHECK_EQ(before_adaptive.sends, after_adaptive.sends);
    CHECK_EQ(before_adaptive.receives, after_adaptive.receives);
    adts_boundaries_preserve_unknown_headers();
    query_is_cheap_and_duration_unknown_is_not_zero();
    read_ahead_eof_is_not_complete_media_observation();
    complete_and_wrap_evidence();
    same_pcr_does_not_join_new_pid_timestamps();
    current_media_regression_survives_independent_probe();
    declared_unobserved_media_does_not_confirm_complete_time();
    endpoints_are_estimated_for_vbr();
    secondary_audio_changes_preserve_estimated_duration();
    tail_starting_with_shifted_secondary_audio_preserves_duration();
    tail_pmt_before_pat_needs_no_playback_catalog();
    sparse_tail_tables_need_the_larger_bounded_window();
    dense_tail_reaches_parsed_eof_with_all_packet_framings();
    overlapping_tail_accepts_audio_before_late_video();
    playback_roster_change_retains_probed_range();
    changing_complete_roster_is_estimated();
    roster_change_preserves_head_and_requires_new_survivor_timestamp();
    complete_roster_requires_one_observed_survivor();
    incompatible_or_unobserved_endpoints_stay_unknown();
    continuing_member_regression_is_not_hidden_by_other_tracks();
    probes_preserve_duration_near_pts_wrap();
    endpoints_spanning_a_wrap_keep_their_duration();
    disjoint_endpoints_reject_a_monotonic_earlier_tail();
    disjoint_endpoints_reject_a_monotonic_earlier_tail(true);
    seeking_preserves_estimated_recording_range();
    budget_and_unverified_input_do_not_make_time();
    independent_probe_preserves_playback_observation();
    deadline_cancel_and_changed_identity();
    std::cout << "duration: all cases passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
