// SPDX-License-Identifier: MPL-2.0
#include "decoder_entry_probe.h"
#include "demux/adts_inspection.hpp"
#include "demux/demux_internal.hpp"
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
                     std::ios::binary);
  CHECK(file.good());
  return {std::istreambuf_iterator<char>(file), {}};
}

static Demux open(fixture::MemorySource &input) {
  auto source = input.source();
  KirinoDemuxConfig c{};
  c.service_id = 1;
  KirinoDemux *d = nullptr;
  CHECK_EQ(kirino_demux_open(&source, &c, &d), KIRINO_OK);
  return {d, kirino_demux_destroy};
}

static void positive_control() {
  KirinoTrackView track{100, 0x101, KIRINO_CODEC_AAC, KIRINO_MEDIA_AUDIO, 1, 90000, nullptr, 0};
  KirinoDecoder *d = nullptr;
  CHECK_EQ(kirino_decoder_create(&track, nullptr, &d), KIRINO_OK);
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
  c.identity_verified = true;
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
  CHECK_LE(result.read_bytes, 1024u * 1024u);
  CHECK_LE(result.read_count, 128u);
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
  fixture::MemorySource input(std::move(input_bytes));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.identity_verified = true;
  config.service_id = 1;
  KirinoRecordingTimeInfo time{};
  CHECK_EQ(kirino_recording_time_probe(&source, &config, &time), KIRINO_OK);
  CHECK_EQ(time.confidence, KIRINO_DURATION_UNKNOWN);
  CHECK_EQ(time.reason, KIRINO_TIME_DISCONTINUITY);
  CHECK(!time.duration.valid);
}

static void declared_unobserved_media_does_not_confirm_complete_time() {
  auto data = bytes("first-video.ts");
  auto replacement = fixture::pmt_tracks(1, 0x100, 0, {{0x02, 0x100, {}}, {0x0f, 0x1f0, {}}});
  for (size_t n = 0; n + 188 <= data.size(); n += 188) {
    auto *packet = data.data() + n;
    if ((((packet[1] & 31) << 8) | packet[2]) != 0x1000 || !(packet[1] & 0x40))
      continue;
    size_t start = 4 + ((packet[3] & 0x20) ? packet[4] + 1 : 0);
    start += packet[start] + 1;
    CHECK_LE(replacement.size(), 188 - start);
    std::fill(packet + start, packet + 188, 255);
    std::copy(replacement.begin(), replacement.end(), packet + start);
  }
  fixture::MemorySource input(std::move(data));
  auto source = input.source();
  KirinoRecordingProbeConfig config{};
  config.identity_verified = true;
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

static void seeking_preserves_estimated_recording_range() {
  fixture::MemorySource playback(bytes("duration-vbr.ts"));
  auto demux = open(playback);
  fixture::MemorySource separate(bytes("duration-vbr.ts"));
  auto source = separate.source();
  KirinoRecordingProbeConfig config{};
  config.service_id = 1;
  config.identity_verified = true;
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
  }
}

static void budget_and_unverified_input_do_not_make_time() {
  fixture::MemorySource input(bytes("duration-vbr.ts"));
  auto source = input.source();
  KirinoRecordingProbeConfig c{};
  c.service_id = 1;
  c.identity_verified = true;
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
  c.identity_verified = true;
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
  c.identity_verified = true;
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
    c.identity_verified = true;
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
  c.identity_verified = true;
  CHECK_EQ(kirino_demux_probe_time_info(d.get(), &source, &c), KIRINO_SOURCE_CHANGED);
  KirinoPacket *packet = nullptr;
  CHECK_EQ(kirino_demux_next(d.get(), &packet), KIRINO_SOURCE_CHANGED);
  CHECK(!packet);
}

int main() {
  try {
    positive_control();
    adts_boundaries_preserve_unknown_headers();
    query_is_cheap_and_duration_unknown_is_not_zero();
    read_ahead_eof_is_not_complete_media_observation();
    complete_and_wrap_evidence();
    same_pcr_does_not_join_new_pid_timestamps();
    declared_unobserved_media_does_not_confirm_complete_time();
    endpoints_are_estimated_for_vbr();
    seeking_preserves_estimated_recording_range();
    budget_and_unverified_input_do_not_make_time();
    independent_probe_preserves_playback_observation();
    deadline_cancel_and_changed_identity();
    std::cout << "duration: 11/11 cases passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
