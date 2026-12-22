// SPDX-License-Identifier: MPL-2.0
#include "carousel_fixture.hpp"
#include "check.hpp"
#include "commercial/probe.hpp"
#include "kirino/commercial.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace kirino::commercial;
constexpr int64_t S = 1'000'000;
constexpr uint16_t kSid = 1;
constexpr uint16_t kAudio = 0x101;
constexpr uint16_t kSecondAudio = 0x102;
constexpr uint16_t kPmt = 0x1000;

std::string root() { return KIRINO_TEST_ROOT; }

int64_t json_number(const std::string &text, const std::string &key) {
  auto at = text.find("\"" + key + "\":");
  CHECK(at != std::string::npos);
  return std::stoll(text.substr(at + key.size() + 3));
}

std::vector<int64_t> json_array(const std::string &text, const std::string &key) {
  auto at = text.find("\"" + key + "\":");
  CHECK(at != std::string::npos);
  auto open = text.find('[', at), close = text.find(']', open);
  CHECK(open != std::string::npos && close != std::string::npos);
  std::vector<int64_t> out;
  std::string body = text.substr(open + 1, close - open - 1);
  size_t pos = 0;
  while (pos < body.size()) {
    size_t next = 0;
    if (body.find_first_of("0123456789", pos) == std::string::npos)
      break;
    pos = body.find_first_of("0123456789", pos);
    out.push_back(std::stoll(body.substr(pos), &next));
    pos += next;
  }
  return out;
}

std::vector<uint8_t> read_all(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  CHECK(f.good());
  f.seekg(0, std::ios::end);
  auto size = size_t(f.tellg());
  f.seekg(0);
  std::vector<uint8_t> bytes(size);
  f.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(size));
  CHECK(f.good());
  return bytes;
}

struct Fixture {
  std::vector<uint8_t> bytes;
  int64_t base_us, first_pos, packet;
  double rate; // Bytes per second.
  std::vector<int64_t> silences, off_grid;

  // Media time and byte of file-time t, t measured from the first audio packet.
  int64_t at(double t) const { return base_us + int64_t(t * S); }

  uint64_t byte(double t) const { return uint64_t(double(first_pos) + t * rate); }
};

const Fixture &load(const std::string &name) {
  static std::map<std::string, Fixture> cache;
  auto found = cache.find(name);
  if (found != cache.end())
    return found->second;
  Fixture f;
  const auto path = root() + "/.local/build/" + name;
  f.bytes = read_all(path + ".ts");
  auto json_bytes = read_all(path + ".json");
  std::string json(json_bytes.begin(), json_bytes.end());
  f.first_pos = json_number(json, "first_audio_pos");
  f.packet = json_number(json, "packet_size");
  auto pts = json_number(json, "first_audio_pts_ticks");
  f.base_us = pts * 100 / 9;
  f.rate = double(f.bytes.size()) / double(json_number(json, "duration_s"));
  f.silences = json_array(json, "silence_centers_us");
  f.off_grid = json_array(json, "off_grid_silence_us");
  return cache.emplace(name, std::move(f)).first->second;
}

const Fixture &base() { return load("commercial-grid"); }

std::vector<uint8_t> slice(const Fixture &f, double t, double seconds, int64_t shift = 0) {
  auto from = uint64_t(int64_t(f.byte(t)) + shift);
  auto count = std::min<uint64_t>(uint64_t(seconds * f.rate), f.bytes.size() - from);
  return {f.bytes.begin() + int64_t(from), f.bytes.begin() + int64_t(from + count)};
}

void mask_pid(std::vector<uint8_t> &bytes, uint16_t pid, int packet = 188) {
  const int prefix = packet - 188;
  size_t start = 0;
  // Find the first sync in the slice.
  for (; start + size_t(packet) * 2 < bytes.size(); ++start)
    if (bytes[start + size_t(prefix)] == 0x47 &&
        bytes[start + size_t(prefix) + size_t(packet)] == 0x47)
      break;
  for (size_t at = start; at + size_t(packet) <= bytes.size(); at += size_t(packet)) {
    uint8_t *p = bytes.data() + at + size_t(prefix);
    if (p[0] != 0x47)
      continue;
    if (uint16_t(((p[1] & 0x1f) << 8) | p[2]) != pid)
      continue;
    p[1] = 0x1f;
    p[2] = 0xff;
    p[3] = 0x10;
  }
}

int64_t nearest(const std::vector<ProbeSilence> &values, int64_t to) {
  int64_t best = INT64_MAX;
  for (const auto &silence : values)
    if (std::llabs(silence.center_us - to) < std::llabs(best - to))
      best = silence.center_us;
  return best;
}

bool has_near(const std::vector<ProbeSilence> &values, int64_t to, int64_t within) {
  return !values.empty() && std::llabs(nearest(values, to) - to) <= within;
}

void window_reports_audio_range_and_silences() {
  const auto &f = base();
  auto bytes = slice(f, 89, 3);
  auto window = decode_window(bytes, kSid, kAudio, f.at(90));
  CHECK(window.has_value());
  CHECK(window->first_us >= f.at(89) - S / 2 && window->first_us <= f.at(89) + S / 2);
  CHECK(window->last_us >= f.at(92) - S / 2 && window->last_us <= f.at(92) + S / 2);
  CHECK(has_near(window->silences, f.silences[2], 50'000));
}

void window_times_follow_a_pts_wrap() {
  const auto &f = load("commercial-grid-wrap");
  // A window past the wrap: its raw PTS are small, its expected time is not.
  auto bytes = slice(f, 104, 3);
  auto window = decode_window(bytes, kSid, kAudio, f.at(105));
  CHECK(window.has_value());
  CHECK(std::llabs(window->first_us - f.at(104)) < S);
  CHECK(std::llabs(window->last_us - f.at(107)) < S);
  CHECK(has_near(window->silences, f.silences[3], 50'000));
  // A window across the wrap keeps times continuous.
  auto across = slice(f, 87.5, 3);
  auto crossing = decode_window(across, kSid, kAudio, f.at(89));
  CHECK(crossing.has_value());
  CHECK(std::llabs(crossing->first_us - f.at(87.5)) < S);
  CHECK(std::llabs(crossing->last_us - f.at(90.5)) < S);
  CHECK(has_near(crossing->silences, f.silences[2], 50'000));
}

void window_starting_mid_packet_still_decodes() {
  const auto &f = base();
  auto bytes = slice(f, 89, 3, 101);
  auto window = decode_window(bytes, kSid, kAudio, f.at(90));
  CHECK(window.has_value());
  CHECK(has_near(window->silences, f.silences[2], 50'000));
}

void window_without_audio_is_empty() {
  const auto &f = base();
  auto bytes = slice(f, 89, 3);
  mask_pid(bytes, kAudio);
  CHECK(!decode_window(bytes, kSid, kAudio, f.at(90)).has_value());
}

void drain_recovers_the_last_decoded_silence() {
  // The generated AAC can shift the silence relative to the fixture's nominal time.
  const auto &f = base();
  const auto center = f.silences[2];
  std::optional<int64_t> shortest_tail;
  for (double end = 89.6; end < 90.8; end += 0.005) {
    auto bytes = slice(f, 88, end - 88);
    auto window = decode_window(bytes, kSid, kAudio, f.at(90));
    if (!window)
      continue;
    for (const auto &silence : window->silences) {
      if (std::llabs(silence.center_us - center) > 50'000)
        continue;
      const auto silence_end = silence.center_us + silence.duration_us / 2;
      const auto tail = window->last_us - silence_end;
      if (!shortest_tail || tail < *shortest_tail)
        shortest_tail = tail;
    }
  }
  CHECK(shortest_tail.has_value());
  CHECK(*shortest_tail >= 0 && *shortest_tail < 80'000);
}

void window_decodes_only_the_requested_pid() {
  const auto &f = load("commercial-grid-two-audio");
  auto bytes = slice(f, 89, 3);
  auto primary = decode_window(bytes, kSid, kAudio, f.at(90));
  CHECK(primary.has_value());
  CHECK(has_near(primary->silences, f.silences[2], 50'000));
  auto second = decode_window(bytes, kSid, kSecondAudio, f.at(90));
  CHECK(second.has_value());
  CHECK(second->silences.empty());
}

void window_after_a_pid_change_uses_the_first_audio() {
  const auto &f = load("commercial-grid-two-audio");
  auto bytes = slice(f, 89, 3);
  auto window = decode_window(bytes, kSid, 0x1abc, f.at(90));
  CHECK(window.has_value());
  CHECK(has_near(window->silences, f.silences[2], 50'000));
}

void window_with_192_byte_packets_decodes() {
  const auto &f = load("commercial-grid-m2ts");
  auto bytes = slice(f, 89, 3);
  auto window = decode_window(bytes, kSid, kAudio, f.at(90));
  CHECK(window.has_value());
  CHECK(has_near(window->silences, f.silences[2], 50'000));
}

void window_in_a_30_mbps_stream_decodes() {
  const auto &f = load("commercial-grid-30mbps");
  auto bytes = slice(f, 89, 2);
  auto window = decode_window(bytes, kSid, kAudio, f.at(90));
  CHECK(window.has_value());
  CHECK(has_near(window->silences, f.silences[2], 50'000));
}

struct Call {
  uint64_t offset;
  size_t count;
};

struct Script {
  const Fixture *f = nullptr;
  std::vector<Call> calls;
  // Replaces the whole answer of call n; a fixture copy otherwise.
  std::function<KirinoStatus(size_t, uint64_t, size_t, uint8_t *, size_t *)> override;
  std::function<uint64_t(uint64_t)> map; // Virtual offset to fixture offset.
  std::function<void(std::vector<uint8_t> &)> transform;

  static KirinoStatus read(void *c, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    auto &s = *static_cast<Script *>(c);
    s.calls.push_back({offset, count});
    const size_t n = s.calls.size() - 1;
    if (s.override)
      return s.override(n, offset, count, out, received);
    std::vector<uint8_t> bytes(count, 0);
    const uint64_t real = s.map ? s.map(offset) : offset;
    const auto have =
        real < s.f->bytes.size() ? std::min<uint64_t>(count, s.f->bytes.size() - real) : 0;
    if (have)
      std::memcpy(bytes.data(), s.f->bytes.data() + real, size_t(have));
    if (s.transform)
      s.transform(bytes);
    std::memcpy(out, bytes.data(), count);
    *received = count;
    return KIRINO_OK;
  }

  KirinoCommercialReader reader() { return {this, read}; }
};

KirinoCommercialWalkRequest request(const Fixture &f, std::vector<int64_t> &anchors,
                                    int64_t position_us, uint64_t position_byte) {
  KirinoCommercialWalkRequest r{};
  r.anchors_us = anchors.data();
  r.anchor_count = anchors.size();
  r.position_us = position_us;
  r.position_byte = position_byte;
  r.bytes_per_second = f.rate;
  r.source_length = f.bytes.size();
  r.ts_service_id = kSid;
  r.audio_pid = kAudio;
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_ECONOMICAL;
  r.probe_window_ms = 2000;
  return r;
}

KirinoCommercialWalkResult run(KirinoCommercialWalkRequest r, Script &s) {
  auto reader = s.reader();
  KirinoCommercialWalkResult result{};
  CHECK_EQ(kirino_commercial_walk(&r, &reader, &result), KIRINO_OK);
  return result;
}

std::vector<uint8_t> nulls(size_t count) {
  std::vector<uint8_t> out(count, 0);
  for (size_t n = 0; n + 188 <= count; n += 188) {
    out[n] = 0x47;
    out[n + 1] = 0x1f;
    out[n + 2] = 0xff;
    out[n + 3] = 0x10;
  }
  return out;
}

void window_without_pmt_is_unlocated_without_retry() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.transform = [](std::vector<uint8_t> &bytes) { mask_pid(bytes, kPmt); };
  std::vector<int64_t> anchors{f.at(60)};
  auto r = request(f, anchors, f.at(60), f.byte(60));
  auto result = run(r, s);
  // +30, +15, +60, +45: every window unlocated on its only read.
  CHECK_EQ(s.calls.size(), 4u);
  CHECK(result.reason == KIRINO_WALK_GRID_ENDED);
  CHECK(!result.has_end);
}

void a_target_behind_the_position_reads_nothing() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[2], f.silences[0]};
  auto r = request(f, anchors, f.silences[4], f.byte(120));
  auto result = run(r, s);
  CHECK(s.calls.empty());
  CHECK_EQ(result.reads, 0u);
  CHECK_EQ(result.bytes, 0u);
  CHECK(!result.has_end);
  CHECK(result.reason == KIRINO_WALK_GRID_ENDED);
}

void transfer_limit_has_a_15s_floor() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // Only +30 is ahead of the position, by 0.5 s; the read must still happen.
  std::vector<int64_t> anchors{f.at(70.5)};
  auto r = request(f, anchors, f.at(100), f.byte(100));
  auto result = run(r, s);
  CHECK(result.reason != KIRINO_WALK_BUDGET_EXHAUSTED);
  CHECK(!s.calls.empty());
  CHECK_EQ(result.reads, s.calls.size());
}

void source_change_and_cancel_are_not_retried() {
  const auto &f = base();
  for (auto status : {KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED}) {
    Script s;
    s.f = &f;
    s.override = [status](size_t, uint64_t, size_t, uint8_t *, size_t *) { return status; };
    std::vector<int64_t> anchors{f.at(60)};
    auto r = request(f, anchors, f.at(60), f.byte(60));
    auto result = run(r, s);
    CHECK_EQ(s.calls.size(), 1u);
    CHECK(!result.has_end);
    CHECK_EQ(result.reads, 1u);
    CHECK(result.reason ==
          (status == KIRINO_SOURCE_CHANGED ? KIRINO_WALK_SOURCE_CHANGED : KIRINO_WALK_CANCELLED));
  }
}

void reader_failure_is_read_failed() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.override = [](size_t, uint64_t, size_t, uint8_t *, size_t *) { return KIRINO_IO_ERROR; };
  std::vector<int64_t> anchors{f.at(60)};
  auto r = request(f, anchors, f.at(60), f.byte(60));
  auto result = run(r, s);
  CHECK_EQ(s.calls.size(), 1u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
}

constexpr uint16_t kEventPid = 0x150;

enum class Marker {
  valid,
  early,
  unrelated_pid,
  bad_crc,
  stale,
  marker_only,
  wrong_sequence,
  aged,
  superseded,
  refreshed_notice,
  refreshed_notice_stale_end
};

Fixture with_end_marker(Marker variant = Marker::valid) {
  const bool refreshed =
      variant == Marker::refreshed_notice || variant == Marker::refreshed_notice_stale_end;
  auto f = load(refreshed ? "commercial-grid" : "commercial-grid-terminal");
  const auto boundary = f.silences[refreshed ? 2 : 1];
  constexpr uint16_t kVideoPid = 0x100;
  auto pmt =
      si_test::section(2, kSid, 0, 0, 0, {0xe1, 0x00, 0xf0, 0, 0x02, 0xe1, 0x00, 0xf0, 0,  0x0f,
                                          0xe1, 0x01, 0xf0, 0, 0x0d, 0xe1, 0x50, 0xf0, 10, 0x52,
                                          1,    0x40, 0xfd, 5, 0,    7,    0x1f, 0xf8, 0});
  const std::array<uint8_t, 19> descriptor{0x40, 17, 0x12, 0x30, 0,   0xff, 0xff, 0xff, 0xff, 0xff,
                                           1,    0,  9,    'C',  'M', '_',  'E',  'N',  'D'};
  auto event = carousel_test::es_section(2, 0x123, std::as_bytes(std::span(descriptor)),
                                         variant == Marker::refreshed_notice ? 22 : 13);
  if (variant == Marker::bad_crc)
    event.back() ^= std::byte{1};
  const auto *data = reinterpret_cast<const uint8_t *>(event.data());
  const auto pid = variant == Marker::unrelated_pid ? kEventPid + 1 : kEventPid;
  const bool marker_only = variant == Marker::marker_only;
  const bool superseded = variant == Marker::superseded || refreshed;
  const auto marker = si_test::packet(pid,
                                      refreshed     ? 3
                                      : superseded  ? 2
                                      : marker_only ? 0
                                                    : 1,
                                      true, {data, event.size()});
  auto preceding = descriptor;
  constexpr std::array<uint8_t, 6> cue{'N', 'C', '0', '0', '1', ' '};
  std::copy(cue.begin(), cue.end(), preceding.begin() + 13);
  preceding[12] = variant == Marker::wrong_sequence ? 7 : 8;
  const auto previous = carousel_test::es_section(
      2, 0x123,
      variant == Marker::stale ? std::span<const std::byte>{}
                               : std::span<const std::byte>(std::as_bytes(std::span(preceding))),
      20);
  const auto *previous_data = reinterpret_cast<const uint8_t *>(previous.data());
  const auto previous_packet = si_test::packet(pid, 0, true, {previous_data, previous.size()});
  const auto repeated_packet = si_test::packet(pid, 2, true, {previous_data, previous.size()});
  const auto newer = carousel_test::es_section(2, 0x123, {}, 21);
  const auto *newer_data = reinterpret_cast<const uint8_t *>(newer.data());
  const auto newer_packet = si_test::packet(pid, 1, true, {newer_data, newer.size()});
  bool inserted = false;
  bool sent_previous = marker_only;
  bool sent_newer = !superseded;
  bool repeated = !refreshed;
  const auto previous_time =
      boundary -
      (variant == Marker::aged || variant == Marker::early || refreshed ? 650'000 : 350'000);
  const auto marker_time = boundary + (refreshed                  ? 800'000
                                       : variant == Marker::early ? -400'000
                                                                  : 400'000);
  int64_t clock_us = 0;
  for (size_t at = 0; at + 188 <= f.bytes.size(); at += 188) {
    auto *packet = f.bytes.data() + at;
    const auto pid = uint16_t((packet[1] & 0x1f) << 8 | packet[2]);
    if (pid == kPmt) {
      const auto replacement = si_test::packet(kPmt, packet[3] & 0x0f, true, pmt);
      std::copy(replacement.begin(), replacement.end(), packet);
    } else if (pid == kVideoPid && (packet[3] & 0x20) && packet[4] >= 7 && (packet[5] & 0x10)) {
      const auto ticks = uint64_t(packet[6]) << 25 | uint64_t(packet[7]) << 17 |
                         uint64_t(packet[8]) << 9 | uint64_t(packet[9]) << 1 | (packet[10] >> 7);
      clock_us = int64_t(ticks * 100 / 9);
    } else if (pid == 0x1fff) {
      if (!sent_previous && clock_us >= previous_time) {
        std::copy(previous_packet.begin(), previous_packet.end(), packet);
        sent_previous = true;
      } else if (!sent_newer && clock_us >= boundary - (refreshed ? 200'000 : 0)) {
        std::copy(newer_packet.begin(), newer_packet.end(), packet);
        sent_newer = true;
      } else if (!repeated && clock_us >= boundary + 200'000) {
        std::copy(repeated_packet.begin(), repeated_packet.end(), packet);
        repeated = true;
      } else if (!inserted && clock_us >= marker_time) {
        std::copy(marker.begin(), marker.end(), packet);
        inserted = true;
      }
    }
  }
  CHECK(inserted);
  return f;
}

void a_fresh_end_stops_a_strong_grid_at_an_observed_boundary() {
  for (auto effort : {KIRINO_COMMERCIAL_SEARCH_ECONOMICAL, KIRINO_COMMERCIAL_SEARCH_THOROUGH}) {
    for (auto variant : {Marker::refreshed_notice, Marker::refreshed_notice_stale_end}) {
      const auto f = with_end_marker(variant);
      std::vector<int64_t> anchors{f.silences[0]};
      auto r = request(f, anchors, f.at(65), f.byte(65));
      r.search_effort = effort;
      Script source;
      source.f = &f;
      const auto result = run(r, source);
      CHECK(result.has_end);
      const auto expected = variant == Marker::refreshed_notice ? f.silences[2] : f.silences.back();
      CHECK(std::llabs(result.end_us - expected) < 50'000);
      CHECK(result.has_end_byte);
      CHECK_EQ(result.reads, source.calls.size());
      CHECK_LE(result.reads, 64u);
      CHECK_LE(result.bytes, uint64_t(256) * 1024 * 1024);
    }
  }
}

bool disturb_first_audio_pts(std::vector<uint8_t> &bytes, uint64_t offset) {
  const size_t first = size_t((188 - offset % 188) % 188);
  for (size_t at = first; at + 188 <= bytes.size(); at += 188) {
    auto *packet = bytes.data() + at;
    CHECK_EQ(packet[0], 0x47);
    if (!(packet[1] & 0x40) || uint16_t((packet[1] & 0x1f) << 8 | packet[2]) != kAudio ||
        !(packet[3] & 0x10))
      continue;
    const size_t payload = (packet[3] & 0x20) ? 5 + size_t(packet[4]) : 4;
    if (payload + 14 > 188)
      continue;
    auto *pes = packet + payload;
    if (pes[0] || pes[1] || pes[2] != 1 || !(pes[7] & 0x80) || pes[8] < 5)
      continue;
    pes[12] ^= 0x40; // Shift the PTS by 8192 ticks, preserving its marker bits.
    return true;
  }
  return false;
}

void marker_checks_reuse_multiple_complete_audio_windows() {
  const auto &f = load("commercial-grid-short-spot");
  std::vector<int64_t> anchors{f.silences.front()};
  auto r = request(f, anchors, f.at(20), f.byte(20));
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_ECONOMICAL;
  Script s;
  s.f = &f;
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences.back()) < 50'000);
  uint64_t total = 0;
  for (const auto &call : s.calls)
    total += call.count;
  CHECK_EQ(result.bytes, total);
  for (int second : {45, 75}) {
    const auto at = f.byte(second);
    CHECK_EQ(std::count_if(s.calls.begin(), s.calls.end(),
                           [&](const auto &part) {
                             return part.offset <= at && at < part.offset + part.count;
                           }),
             1);
  }
}

void a_marker_reuses_overlapping_retry_bytes_and_rejects_partial_data() {
  const auto &f = load("commercial-grid-short-spot");
  std::vector<int64_t> anchors{f.silences.front()};
  enum class Response { complete, partial, changed, cancelled };
  for (double delta : {-1.25, 1.25, -0.6}) {
    const auto r = request(f, anchors, f.at(20), f.byte(20 + delta));
    for (auto response :
         {Response::complete, Response::partial, Response::changed, Response::cancelled}) {
      Script s;
      s.f = &f;
      int marker_reads = 0;
      s.override = [&](size_t n, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
        if (n >= 2 && offset >= f.byte(41) && offset < f.byte(47)) {
          ++marker_reads;
          for (size_t i = 0; i < 2; ++i) {
            const auto &part = s.calls[i];
            CHECK(offset + count <= part.offset || offset >= part.offset + part.count);
          }
          if (response == Response::cancelled)
            return KIRINO_CANCELLED;
          if (response == Response::changed)
            return KIRINO_SOURCE_CHANGED;
          if (response == Response::partial)
            --count;
        }
        CHECK(offset + count <= f.bytes.size());
        std::memcpy(out, f.bytes.data() + offset, count);
        *received = count;
        return KIRINO_OK;
      };
      const auto result = run(r, s);
      CHECK_EQ(result.reads, s.calls.size());
      CHECK(marker_reads > 0);
      if (response == Response::cancelled || response == Response::changed) {
        CHECK(!result.has_end && !result.has_end_byte);
        CHECK_EQ(marker_reads, 1);
      } else {
        CHECK(result.has_end);
        CHECK(std::llabs(result.end_us - f.silences[response == Response::complete ? 4 : 2]) <
              50'000);
        if (response == Response::complete)
          CHECK_EQ(marker_reads, delta == -0.6 ? 2 : 1);
      }
    }
  }
}

void a_long_opening_and_a_split_fade_use_the_selected_audio() {
  const auto &f = load("commercial-grid-long-spot");
  CHECK_EQ(f.silences.size(), 8u);
  for (bool fade : {false, true}) {
    const int start = fade ? 170 : 20;
    std::vector<int64_t> anchors{f.silences[fade ? 4 : 0]};
    auto r = request(f, anchors, f.at(start), f.byte(start));
    for (int ms : {1500, 2000, 4000}) {
      r.probe_window_ms = ms;
      Script s;
      s.f = &f;
      const auto found = run(r, s);
      CHECK(found.has_end && found.has_end_byte);
      CHECK(std::llabs(found.end_us - f.silences[fade ? 7 : 3]) < 50'000);
      CHECK_EQ(found.reads, s.calls.size());
      CHECK_LE(found.reads, 64u);
      CHECK_LE(found.bytes, uint64_t(256) * 1024 * 1024);
    }
    Script other;
    other.f = &f;
    r.audio_pid = 0x1abc;
    const auto result = run(r, other);
    CHECK_EQ(result.has_end, fade);
    if (fade)
      CHECK(std::llabs(result.end_us - f.silences[6]) < 50'000);
  }
}

void a_ten_second_spot_requires_complete_reads_on_the_selected_audio() {
  const auto &f = load("commercial-grid-short-spot");
  CHECK_EQ(f.silences.size(), 5u);
  std::vector<int64_t> anchors{f.silences.front()};
  auto r = request(f, anchors, f.at(20), f.byte(20));
  // The ordinary grid ends at 75 s. Falling back to another PID can find it,
  // but must not follow the additional boundaries at 85 and 100 s.
  Script fallback;
  fallback.f = &f;
  auto missing_pid = r;
  missing_pid.audio_pid = 0x1abc;
  const auto original = run(missing_pid, fallback);
  CHECK(original.has_end && original.has_end_byte);
  CHECK(std::llabs(original.end_us - f.silences[2]) < 50'000);

  for (auto effort : {KIRINO_COMMERCIAL_SEARCH_ECONOMICAL, KIRINO_COMMERCIAL_SEARCH_THOROUGH}) {
    Script clean;
    clean.f = &f;
    r.search_effort = effort;
    const auto extended = run(r, clean);
    CHECK(extended.has_end && extended.has_end_byte);
    CHECK_EQ(extended.reason, KIRINO_WALK_GRID_ENDED);
    CHECK(std::llabs(extended.end_us - f.silences.back()) < 50'000);
    CHECK(std::fabs(double(extended.end_byte) - double(f.byte(100))) < f.rate);
    CHECK_EQ(extended.reads, clean.calls.size());
    CHECK_LE(extended.reads, 64u);
    CHECK_LE(extended.bytes, uint64_t(256) * 1024 * 1024);
  }

  r.search_effort = KIRINO_COMMERCIAL_SEARCH_ECONOMICAL;
  // A complete silence in a discontinuous window must not support an extension.
  for (int second : {45, 100}) {
    Script discontinuous;
    discontinuous.f = &f;
    bool disturbed = false;
    discontinuous.transform = [&](auto &bytes) {
      const auto [offset, count] = discontinuous.calls.back();
      if (disturbed || f.byte(second) < offset || f.byte(second) >= offset + count)
        return;
      CHECK(disturb_first_audio_pts(bytes, offset));
      const auto window = decode_window(bytes, kSid, kAudio, f.at(second));
      CHECK(window && !window->continuous_audio);
      CHECK(has_near(window->silences, f.at(second), 50'000));
      disturbed = true;
    };
    const auto result = run(r, discontinuous);
    CHECK(disturbed);
    CHECK(result.has_end && result.has_end_byte);
    CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
  }

  for (int second : {85, 100, 115}) {
    for (auto status : {KIRINO_OK, KIRINO_IO_ERROR, KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED}) {
      Script source;
      bool injected = false;
      source.override = [&](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
        CHECK(!injected);
        CHECK_LE(offset + count, f.bytes.size());
        if (offset <= f.byte(second) && f.byte(second) < offset + count) {
          injected = true;
          if (status != KIRINO_OK)
            return status;
          --count; // Leave any closed silence intact but truncate the range.
        }
        std::memcpy(out, f.bytes.data() + offset, count);
        *received = count;
        return KIRINO_OK;
      };
      const auto result = run(r, source);
      CHECK(injected);
      CHECK_EQ(result.reads, source.calls.size());
      if (status == KIRINO_SOURCE_CHANGED || status == KIRINO_CANCELLED) {
        CHECK(!result.has_end && !result.has_end_byte);
        CHECK_EQ(result.reason,
                 status == KIRINO_CANCELLED ? KIRINO_WALK_CANCELLED : KIRINO_WALK_SOURCE_CHANGED);
      } else {
        CHECK(result.has_end && result.has_end_byte);
        CHECK_EQ(result.reason, KIRINO_WALK_GRID_ENDED);
        if (second == 115) {
          CHECK(std::llabs(result.end_us - f.silences.back()) < 50'000);
          CHECK(std::fabs(double(result.end_byte) - double(f.byte(100))) < f.rate);
        } else {
          CHECK_EQ(result.end_us, original.end_us);
          CHECK_EQ(result.end_byte, original.end_byte);
        }
      }
    }
  }
}

// The short-spot recording with a data carousel, and optionally an end marker.
Fixture with_event_route(std::optional<int64_t> marker_us) {
  auto f = load("commercial-grid-short-spot");
  const auto pmt =
      si_test::section(2, kSid, 0, 0, 0, {0xe1, 0x00, 0xf0, 0, 0x02, 0xe1, 0x00, 0xf0, 0,  0x0f,
                                          0xe1, 0x01, 0xf0, 0, 0x0d, 0xe1, 0x50, 0xf0, 10, 0x52,
                                          1,    0x40, 0xfd, 5, 0,    7,    0x1f, 0xf8, 0});
  const auto event = [](uint8_t version, uint8_t id, std::string_view text, uint8_t counter) {
    std::array<uint8_t, 19> descriptor{0x40, 17,   0x12, 0x30, 0, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 1,    0, id};
    std::copy(text.begin(), text.end(), descriptor.begin() + 13);
    const auto section =
        carousel_test::es_section(2, 0x123, std::as_bytes(std::span(descriptor)), version);
    const auto *data = reinterpret_cast<const uint8_t *>(section.data());
    return si_test::packet(kEventPid, counter, true, {data, section.size()});
  };
  const auto notice = event(20, 8, "NC001 ", 0), end = event(22, 9, "CM_END", 1);
  int sent = 0;
  int64_t clock_us = 0;
  for (size_t at = 0; at + 188 <= f.bytes.size(); at += 188) {
    auto *packet = f.bytes.data() + at;
    const auto pid = uint16_t((packet[1] & 0x1f) << 8 | packet[2]);
    if (pid == kPmt) {
      const auto replacement = si_test::packet(kPmt, packet[3] & 0x0f, true, pmt);
      std::copy(replacement.begin(), replacement.end(), packet);
    } else if (pid == 0x100 && (packet[3] & 0x20) && packet[4] >= 7 && (packet[5] & 0x10)) {
      const auto ticks = uint64_t(packet[6]) << 25 | uint64_t(packet[7]) << 17 |
                         uint64_t(packet[8]) << 9 | uint64_t(packet[9]) << 1 | (packet[10] >> 7);
      clock_us = int64_t(ticks * 100 / 9);
    } else if (pid == 0x1fff && marker_us && sent < 2 &&
               clock_us >= *marker_us - (sent ? 0 : 400'000)) {
      const auto &replacement = sent ? end : notice;
      std::copy(replacement.begin(), replacement.end(), packet);
      ++sent;
    }
  }
  CHECK_EQ(sent, marker_us ? 2 : 0);
  return f;
}

void an_extension_waits_for_the_whole_end_marker_interval() {
  const auto silences = load("commercial-grid-short-spot").silences;
  for (bool marker : {false, true}) {
    // Accepted up to 2.5 s after the silence, past the ordinary marker window.
    const auto f = with_event_route(marker ? std::optional(silences[2] + 2'100'000) : std::nullopt);
    std::vector<int64_t> anchors{f.silences.front()};
    Script source;
    source.f = &f;
    const auto result = run(request(f, anchors, f.at(20), f.byte(20)), source);
    CHECK(result.has_end && result.has_end_byte);
    CHECK(std::llabs(result.end_us - f.silences[marker ? 2 : 4]) < 50'000);
    CHECK_EQ(result.reads, source.calls.size());
    CHECK_LE(result.reads, 64u);
  }
}

void a_request_can_limit_the_walked_anchors() {
  const auto &f = base();
  // From the newest anchor both points miss; the older one finds 60 s.
  std::vector<int64_t> anchors{f.at(38), f.silences[0]};
  auto r = request(f, anchors, f.at(40), f.byte(40));
  for (size_t limit : {0, 1, 2, 9}) {
    r.walked_anchor_count = limit;
    Script source;
    source.f = &f;
    CHECK_EQ(run(r, source).has_end, limit != 1);
  }
}

void a_pair_needs_audio_on_both_sides_of_each_empty_point() {
  const auto &f = load("commercial-grid-short-spot");
  std::vector<int64_t> anchors{f.silences[1], f.silences[0]};
  auto r = request(f, anchors, f.at(50), f.byte(50));
  for (int ms : {1500, 2000, 4000}) {
    r.probe_window_ms = ms;
    Script complete;
    complete.f = &f;
    const auto extended = run(r, complete);
    CHECK(extended.has_end);
    CHECK(std::llabs(extended.end_us - f.silences[4]) < 50'000);
  }
  r.probe_window_ms = 2000;
  // Audio stops just after the +40 s point, so a silence there could be missed.
  Script cut;
  cut.f = &f;
  bool stopped = false;
  cut.transform = [&](std::vector<uint8_t> &bytes) {
    const auto [offset, count] = cut.calls.back();
    const auto stop = f.byte(115.2);
    if (offset + count <= stop || offset >= f.byte(120))
      return;
    const auto from = offset < stop ? int64_t(stop - offset) : 0;
    std::vector<uint8_t> tail(bytes.begin() + from, bytes.end());
    mask_pid(tail, kAudio);
    std::copy(tail.begin(), tail.end(), bytes.begin() + from);
    if (offset < stop && !stopped) {
      const auto window = decode_window(bytes, kSid, kAudio, f.at(115));
      CHECK(window && window->continuous_audio);
      CHECK(window->last_us > f.at(115) - 100'000 && window->last_us < f.at(115) + 600'000);
      stopped = true;
    }
  };
  const auto result = run(r, cut);
  CHECK(stopped);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
}

void a_fresh_end_retries_a_discontinuous_window_head_with_a_small_tail() {
  const auto f = with_end_marker(Marker::refreshed_notice);
  std::vector<int64_t> anchors{f.silences[0]};
  const auto r = request(f, anchors, f.at(65), f.byte(65));
  Script clean;
  clean.f = &f;
  const auto expected = run(r, clean);
  CHECK(expected.has_end);
  CHECK(std::llabs(expected.end_us - f.silences[2]) < 50'000);
  // The confirmation now reads only the two sides of the 90 s probe.
  CHECK(clean.calls.size() >= 3);
  const auto confirmation = clean.calls.end() - 2;
  CHECK_EQ(confirmation->offset + confirmation->count, clean.calls.front().offset);
  CHECK_EQ(clean.calls.back().offset, clean.calls.front().offset + clean.calls.front().count);
  const auto tail = clean.calls.back().offset + clean.calls.back().count;
  CHECK_LE(tail, f.bytes.size());
  std::vector<uint8_t> damaged(f.bytes.begin() + int64_t(confirmation->offset),
                               f.bytes.begin() + int64_t(tail));
  CHECK(disturb_first_audio_pts(damaged, confirmation->offset));
  const auto window = decode_window(damaged, kSid, kAudio, f.silences[2]);
  CHECK(window.has_value());
  CHECK(!window->continuous_audio);
  CHECK(has_near(window->silences, f.silences[2], 50'000));

  enum class Tail { complete, truncated, failed, changed, cancelled };
  for (auto mode :
       {Tail::complete, Tail::truncated, Tail::failed, Tail::changed, Tail::cancelled}) {
    Script source;
    bool injected = false;
    size_t tails = 0;
    source.override = [&](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
      if (!injected && offset == confirmation->offset && count == confirmation->count) {
        std::memcpy(out, damaged.data(), count);
        *received = count;
        injected = true;
        return KIRINO_OK;
      }
      if (injected && offset == tail) {
        ++tails;
        CHECK_GT(count, 0u);
        CHECK_LE(count, size_t(std::ceil(.25 * f.rate)));
        if (mode == Tail::failed)
          return KIRINO_IO_ERROR;
        if (mode == Tail::changed)
          return KIRINO_SOURCE_CHANGED;
        if (mode == Tail::cancelled)
          return KIRINO_CANCELLED;
        if (mode == Tail::truncated)
          --count;
      }
      CHECK_LE(offset + count, f.bytes.size());
      std::memcpy(out, f.bytes.data() + offset, count);
      *received = count;
      return KIRINO_OK;
    };
    const auto result = run(r, source);
    CHECK(injected);
    CHECK_EQ(tails, 1u);
    CHECK_EQ(result.reads, source.calls.size());
    CHECK_LE(result.reads, 64u);
    CHECK_LE(result.bytes, uint64_t(256) * 1024 * 1024);
    if (mode == Tail::changed || mode == Tail::cancelled) {
      CHECK(!result.has_end);
      CHECK(result.reason ==
            (mode == Tail::changed ? KIRINO_WALK_SOURCE_CHANGED : KIRINO_WALK_CANCELLED));
      CHECK_EQ(source.calls.back().offset, tail);
    } else {
      CHECK(result.has_end);
      CHECK(result.reason == expected.reason);
      const auto end = mode == Tail::complete ? f.silences[2] : f.silences.back();
      CHECK(std::llabs(result.end_us - end) < 50'000);
      if (mode == Tail::complete) {
        CHECK_EQ(result.reads, expected.reads + 1);
        CHECK_EQ(result.bytes, expected.bytes + source.calls.back().count);
      }
    }
  }
}

void a_verified_middle_boundary_prevents_a_terminal_overskip() {
  const auto f = with_end_marker();
  std::vector<int64_t> anchors{f.silences[0]};
  const auto r = request(f, anchors, f.at(20), f.byte(20));
  Script without_marker;
  without_marker.f = &f;
  without_marker.transform = [](auto &bytes) { mask_pid(bytes, kEventPid); };
  const auto unconfirmed = run(r, without_marker);
  CHECK(unconfirmed.has_end);
  CHECK(std::llabs(unconfirmed.end_us - f.silences[2]) < 50'000);

  Script with_marker;
  with_marker.f = &f;
  const auto confirmed = run(r, with_marker);
  CHECK(confirmed.has_end);
  CHECK(std::llabs(confirmed.end_us - f.silences[1]) < 50'000);
  CHECK(confirmed.has_end_byte);
  CHECK(std::fabs(double(confirmed.end_byte) - double(f.byte(30))) < f.rate);

  Script just_before_end;
  just_before_end.f = &f;
  const auto late_press = request(f, anchors, f.at(29.6), f.byte(29.6));
  const auto at_boundary = run(late_press, just_before_end);
  CHECK(at_boundary.has_end);
  CHECK(std::llabs(at_boundary.end_us - f.silences[1]) < 50'000);
}

void unavailable_fresh_confirmation_preserves_or_invalidates_the_end() {
  const auto f = with_end_marker(Marker::refreshed_notice);
  std::vector<int64_t> anchors{f.silences[0]};
  const auto r = request(f, anchors, f.at(65), f.byte(65));
  for (auto status : {KIRINO_IO_ERROR, KIRINO_OK, KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED}) {
    Script source;
    source.f = &f;
    int confirmations = 0;
    source.override = [&](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
      // Truncate or reject the missing prefix before the first 90 s window.
      if (offset < source.calls.front().offset && offset + count == source.calls.front().offset) {
        ++confirmations;
        if (status != KIRINO_OK)
          return status;
        --count;
      }
      std::memcpy(out, f.bytes.data() + offset, count);
      *received = count;
      return KIRINO_OK;
    };
    const auto result = run(r, source);
    CHECK_GT(confirmations, 0);
    CHECK_LE(confirmations, 4);
    if (status == KIRINO_SOURCE_CHANGED || status == KIRINO_CANCELLED) {
      CHECK(!result.has_end);
      CHECK(result.reason ==
            (status == KIRINO_SOURCE_CHANGED ? KIRINO_WALK_SOURCE_CHANGED : KIRINO_WALK_CANCELLED));
      CHECK_EQ(confirmations, 1);
    } else {
      CHECK(result.has_end);
      CHECK(std::llabs(result.end_us - f.silences.back()) < 50'000);
    }
  }
}

void an_unverified_event_does_not_move_a_terminal_landing() {
  for (auto variant :
       {Marker::early, Marker::unrelated_pid, Marker::bad_crc, Marker::stale, Marker::marker_only,
        Marker::wrong_sequence, Marker::aged, Marker::superseded}) {
    const auto f = with_end_marker(variant);
    std::vector<int64_t> anchors{f.silences[0]};
    const auto r = request(f, anchors, f.at(20), f.byte(20));
    Script source;
    source.f = &f;
    const auto result = run(r, source);
    CHECK(result.has_end);
    CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
  }
}

void a_short_step_past_a_verified_boundary_keeps_that_boundary() {
  const auto f = with_end_marker();
  // This anchor's +30 s target misses the short pause. The walk reaches it
  // with +15 s from the earlier silence.
  std::vector<int64_t> anchors{f.silences[0] - 200'000};
  const auto r = request(f, anchors, f.at(20), f.byte(20));
  Script without_marker;
  without_marker.f = &f;
  without_marker.transform = [](auto &bytes) { mask_pid(bytes, kEventPid); };
  const auto unconfirmed = run(r, without_marker);
  CHECK(unconfirmed.has_end);
  CHECK(std::llabs(unconfirmed.end_us - f.silences[2]) < 50'000);

  Script with_marker;
  with_marker.f = &f;
  const auto confirmed = run(r, with_marker);
  CHECK(confirmed.has_end);
  CHECK(std::llabs(confirmed.end_us - f.silences[1]) < 50'000);
}

void an_unavailable_end_confirmation_respects_the_source_status() {
  const auto f = with_end_marker();
  std::vector<int64_t> anchors{f.silences[0]};
  const auto r = request(f, anchors, f.at(20), f.byte(20));
  for (auto status : {KIRINO_IO_ERROR, KIRINO_OK, KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED}) {
    Script source;
    source.f = &f;
    int confirmations = 0;
    source.override = [&](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
      if (offset <= f.byte(30) && offset + count > f.byte(30)) {
        ++confirmations;
        if (status != KIRINO_OK)
          return status;
        --count;
      }
      std::memcpy(out, f.bytes.data() + offset, count);
      *received = count;
      return KIRINO_OK;
    };
    const auto result = run(r, source);
    CHECK_EQ(confirmations, 1);
    if (status == KIRINO_SOURCE_CHANGED || status == KIRINO_CANCELLED) {
      CHECK(!result.has_end);
      CHECK(result.reason ==
            (status == KIRINO_SOURCE_CHANGED ? KIRINO_WALK_SOURCE_CHANGED : KIRINO_WALK_CANCELLED));
    } else {
      CHECK(result.has_end);
      CHECK(result.reason == KIRINO_WALK_GRID_ENDED);
      CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
    }
  }
}

void a_short_pause_in_the_same_scene_does_not_extend_a_break() {
  const auto &f = load("commercial-grid-scene");
  Script source;
  source.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.at(31), f.byte(31));
  r.source_length = f.byte(130);
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  const auto result = run(r, source);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[1]) < 50'000);
}

void a_short_end_with_a_picture_cut_is_kept() {
  const auto &f = load("commercial-grid-scene");
  Script source;
  source.f = &f;
  std::vector<int64_t> anchors{f.silences[2]};
  auto r = request(f, anchors, f.at(121), f.byte(121));
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  const auto result = run(r, source);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[4]) < 50'000);
}

void a_short_end_with_no_decodable_video_is_kept() {
  const auto &f = load("commercial-grid-scene");
  Script source;
  source.f = &f;
  source.transform = [](auto &bytes) { mask_pid(bytes, 0x100); };
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.at(31), f.byte(31));
  r.source_length = f.byte(130);
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  const auto result = run(r, source);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
}

void a_scene_lead_in_failure_keeps_only_current_source_evidence() {
  const auto &f = load("commercial-grid-scene");
  for (const auto status : {KIRINO_SOURCE_CHANGED, KIRINO_CANCELLED, KIRINO_IO_ERROR, KIRINO_OK}) {
    Script source;
    source.f = &f;
    bool saw_lead_in = false;
    source.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out,
                          size_t *received) {
      if (call > 0) {
        const auto &later = source.calls[call - 1];
        if (offset + count == later.offset &&
            std::fabs(double(later.offset) - f.byte(120)) < 2 * f.rate) {
          saw_lead_in = true;
          if (status == KIRINO_OK) {
            std::memcpy(out, f.bytes.data() + offset, count - 1);
            *received = count - 1;
          }
          return status;
        }
      }
      std::memcpy(out, f.bytes.data() + offset, count);
      *received = count;
      return KIRINO_OK;
    };
    std::vector<int64_t> anchors{f.silences[0]};
    auto r = request(f, anchors, f.at(31), f.byte(31));
    r.source_length = f.byte(130);
    r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
    const auto result = run(r, source);
    CHECK(saw_lead_in);
    if (status == KIRINO_IO_ERROR || status == KIRINO_OK) {
      CHECK(result.has_end);
      CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
    } else {
      CHECK(!result.has_end);
      CHECK(result.reason ==
            (status == KIRINO_SOURCE_CHANGED ? KIRINO_WALK_SOURCE_CHANGED : KIRINO_WALK_CANCELLED));
    }
  }
}

void walk_reads_only_the_predicted_windows() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[6]) < 50'000);
  // Five regular probes and two pairs of missing edges around 90/120 s.
  CHECK_EQ(s.calls.size(), 9u);
  CHECK_EQ(result.reads, s.calls.size());
  uint64_t total = 0;
  for (size_t i = 0; i < s.calls.size(); ++i) {
    const auto &call = s.calls[i];
    total += call.count;
    for (size_t j = 0; j < i; ++j)
      CHECK(call.offset + call.count <= s.calls[j].offset ||
            s.calls[j].offset + s.calls[j].count <= call.offset);
  }
  CHECK_EQ(result.bytes, total);
  for (size_t i : {0u, 1u}) {
    const auto &window = s.calls[i];
    const auto &prefix = s.calls[5 + i * 2];
    const auto &suffix = s.calls[6 + i * 2];
    CHECK_EQ(prefix.offset + prefix.count, window.offset);
    CHECK_EQ(window.offset + window.count, suffix.offset);
    CHECK_EQ(prefix.count + window.count + suffix.count, size_t(3.25 * f.rate));
  }
}

void walk_corrects_a_wrong_byte_prediction() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.bytes_per_second = f.rate * 0.7;
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[6]) < 50'000);
  // The first window of the +30 target lands 7 s early and is corrected.
  CHECK(s.calls.size() >= 2u);
  const auto first = double(s.calls[0].offset) + double(s.calls[0].count) / 2;
  const auto corrected = double(s.calls[1].offset) + double(s.calls[1].count) / 2;
  CHECK(std::fabs(first - double(f.byte(90))) > 4 * f.rate);
  CHECK(std::fabs(corrected - double(f.byte(90))) < 1.0 * f.rate);
}

void a_low_rate_estimate_still_reaches_the_last_silence() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.bytes_per_second = f.rate * 0.7;
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[6]) < 50'000);
}

void window_ending_in_a_silence_reports_where_it_began() {
  const auto &f = base();
  // Cut inside the silence around 90 s.
  std::optional<WindowResult> open;
  for (double end = 89.6; end < 90.4 && !open; end += 0.02) {
    auto window = decode_window(slice(f, 88, end - 88), kSid, kAudio, f.at(90));
    CHECK(window.has_value());
    if (window->open_silence_start_us && window->last_us > f.silences[2] - 200'000 &&
        window->last_us < f.silences[2] + 400'000)
      open = window;
  }
  CHECK(open.has_value());
  CHECK(!has_near(open->silences, f.silences[2], 600'000));
  CHECK(std::llabs(*open->open_silence_start_us - (f.silences[2] - S / 2)) < 50'000);
  // A window past the end of the silence has closed it.
  auto closed = decode_window(slice(f, 88, 4), kSid, kAudio, f.at(90));
  CHECK(closed.has_value());
  CHECK(!closed->open_silence_start_us);
  CHECK(has_near(closed->silences, f.silences[2], 50'000));
}

void a_window_ending_in_a_silence_is_read_once_more() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // Stop after the first target's reads, to count them.
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    if (call == 2)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{f.silences[0]};
  // The position's byte is early, so the first window stops inside the silence.
  auto r = request(f, anchors, f.silences[0], f.byte(60) - uint64_t(0.8 * f.rate));
  auto result = run(r, s);
  CHECK_EQ(s.calls.size(), 3u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
  // The first window really stopped inside it, and the retry read only new bytes.
  const auto &first = s.calls[0];
  std::vector<uint8_t> held(f.bytes.begin() + int64_t(first.offset),
                            f.bytes.begin() + int64_t(first.offset + first.count));
  auto window = decode_window(held, kSid, kAudio, f.silences[2]);
  CHECK(window.has_value());
  CHECK(window->open_silence_start_us.has_value());
  CHECK(!has_near(window->silences, f.silences[2], 600'000));
  CHECK(window->last_us + 100'000 >= f.silences[2]);
  CHECK(s.calls[1].offset >= first.offset + first.count);
  // The retry window starts 0.2 s before the silence, so it ends a window later.
  const double middle_byte = double(first.offset) + double(first.count) / 2;
  const int64_t middle = window->first_us + (window->last_us - window->first_us) / 2;
  const double slope =
      (middle_byte - double(r.position_byte)) * 1e6 / double(middle - r.position_us);
  const double rate = std::clamp(slope, 0.5 * f.rate, 1.5 * f.rate);
  const double start = middle_byte + double(*window->open_silence_start_us - middle) / 1e6 * rate;
  const double expected_end = start + double(size_t(2.0 * f.rate)) - 0.2 * rate;
  CHECK(std::fabs(double(s.calls[1].offset + s.calls[1].count) - expected_end) < 0.05 * f.rate);
}

void open_silence_starting_over_600ms_before_the_target_is_read_again() {
  const auto &f = base();
  // The window's audio stops inside the silence around 90 s.
  const uint64_t center = f.byte(89.3);
  const uint64_t count = uint64_t(2.0 * f.rate);
  const std::vector<uint8_t> held(f.bytes.begin() + int64_t(center - count / 2),
                                  f.bytes.begin() + int64_t(center - count / 2 + count));
  auto window = decode_window(held, kSid, kAudio, f.at(89.3));
  CHECK(window.has_value());
  CHECK(window->open_silence_start_us.has_value());
  const int64_t target = *window->open_silence_start_us + 640'000;
  CHECK(window->first_us <= target && target <= window->last_us + 100'000);
  Script s;
  s.f = &f;
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    if (call == 2)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{target - 30 * S};
  auto r = request(f, anchors, target - 30 * S, center - uint64_t(30 * f.rate));
  auto result = run(r, s);
  // The window is read again before the walk moves to the next target.
  CHECK_EQ(s.calls.size(), 3u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
}

void overlapping_retries_finish_a_silence_without_another_read() {
  const auto &f = base();
  std::vector<int64_t> anchors{f.silences[0]};
  // The low rate estimate gives windows shorter than the silence. Each
  // starting estimate cuts a different side of the silence on the first read.
  for (double position_estimate : {76.07, 76.36}) {
    Script s;
    s.f = &f;
    auto r = request(f, anchors, f.silences[0], f.byte(position_estimate));
    r.bytes_per_second = f.rate * 0.46;
    r.source_length = f.byte(93);
    const auto result = run(r, s);
    CHECK(result.has_end);
    CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
    CHECK_EQ(result.reads, 2u);
  }
}

void a_window_opening_inside_a_silence_is_read_earlier() {
  const auto &f = base();
  const uint64_t center = f.byte(91.2);
  const uint64_t count = uint64_t(2.0 * f.rate);
  const std::vector<uint8_t> held(f.bytes.begin() + int64_t(center - count / 2),
                                  f.bytes.begin() + int64_t(center - count / 2 + count));
  auto window = decode_window(held, kSid, kAudio, f.at(91.2));
  CHECK(window.has_value());
  CHECK(window->open_head_end_us.has_value());
  const int64_t target = f.at(90.1);
  CHECK(target <= *window->open_head_end_us + 600'000);
  Script s;
  s.f = &f;
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    if (call == 2)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{target - 30 * S};
  auto r = request(f, anchors, target - 30 * S, center - uint64_t(30 * f.rate));
  auto result = run(r, s);
  CHECK_EQ(s.calls.size(), 3u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);
  // The retry starts before the silence and asks only for bytes not held.
  CHECK(s.calls[1].offset <= f.byte(89.5));
  CHECK(s.calls[1].offset + s.calls[1].count <= s.calls[0].offset);
}

void a_head_silence_is_not_reported_as_a_silence() {
  const auto &f = base();
  auto window = decode_window(slice(f, 90.2, 2), kSid, kAudio, f.at(91.2));
  CHECK(window.has_value());
  CHECK(window->silences.empty());
  CHECK(window->open_head_end_us.has_value());
  CHECK(std::llabs(*window->open_head_end_us - (f.silences[2] + S / 2)) < 50'000);
  CHECK(!window->open_silence_start_us);
  // Windows that start in sound report no head, wherever the cut falls.
  for (int n = 0; n < 8; ++n) {
    const double start = 92 + 0.137 * n;
    auto sound = decode_window(slice(f, start, 2), kSid, kAudio, f.at(start + 1));
    CHECK(sound.has_value());
    CHECK(!sound->open_head_end_us);
  }
}

void a_head_silence_far_from_the_target_does_not_cost_a_read() {
  const auto &f = base();
  const uint64_t center = f.byte(91.3);
  const int64_t target = f.at(91.3);
  const uint64_t count = uint64_t(2.0 * f.rate);
  const std::vector<uint8_t> held(f.bytes.begin() + int64_t(center - count / 2),
                                  f.bytes.begin() + int64_t(center - count / 2 + count));
  auto window = decode_window(held, kSid, kAudio, target);
  CHECK(window.has_value());
  CHECK(window->open_head_end_us.has_value());
  CHECK(target > *window->open_head_end_us + 600'000);
  CHECK(window->first_us <= target && target <= window->last_us);
  Script s;
  s.f = &f;
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    if (call == 1)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{target - 30 * S};
  auto r = request(f, anchors, target - 30 * S, center - uint64_t(30 * f.rate));
  auto result = run(r, s);
  // The next read is the +15 s point, not a retry of this target.
  CHECK_EQ(s.calls.size(), 2u);
  CHECK(s.calls[1].offset + s.calls[1].count + uint64_t(10 * f.rate) <= s.calls[0].offset);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(!result.has_end);
}

void a_window_inside_a_silence_uses_the_tail_rule() {
  const auto &f = base();
  // Audio exists only inside the silence around 90 s, so every window that
  // holds audio lies wholly inside it.
  auto masked = f.bytes;
  const uint64_t quiet_from = f.byte(89.6), quiet_to = f.byte(90.4);
  for (uint64_t at = 0; at + 188 <= masked.size(); at += 188) {
    uint8_t *p = masked.data() + at;
    if (uint16_t(((p[1] & 0x1f) << 8) | p[2]) == kAudio && (at < quiet_from || at >= quiet_to)) {
      p[1] = 0x1f;
      p[2] = 0xff;
      p[3] = 0x10;
    }
  }
  const uint64_t center = f.byte(90.0);
  const uint64_t count = uint64_t(2.0 * f.rate);
  const std::vector<uint8_t> held(masked.begin() + int64_t(center - count / 2),
                                  masked.begin() + int64_t(center - count / 2 + count));
  auto window = decode_window(held, kSid, kAudio, f.at(90.0));
  CHECK(window.has_value());
  CHECK(window->open_silence_start_us.has_value());
  CHECK(!window->open_head_end_us);
  CHECK(window->silences.empty());
  // Over 0.6 s past the start of the silence, and still covered by the audio.
  const int64_t target = *window->open_silence_start_us + 700'000;
  CHECK(window->first_us <= target && target <= window->last_us + 100'000);
  Script s;
  s.f = &f;
  s.override = [&](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    std::memcpy(out, masked.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{target - 30 * S};
  auto r = request(f, anchors, target - 30 * S, center - uint64_t(30 * f.rate));
  auto result = run(r, s);
  CHECK(!result.has_end);
  CHECK(result.reason == KIRINO_WALK_GRID_ENDED);
  // The retry moves toward the end of the silence and asks only for new bytes.
  CHECK(s.calls.size() >= 2u);
  CHECK(s.calls[1].offset >= s.calls[0].offset + s.calls[0].count);
  CHECK(result.reads <= 16u);
}

void the_next_anchor_is_the_true_center_after_a_head_retry() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  // The position's byte is late, so the first window opens inside the silence.
  auto r = request(f, anchors, f.silences[0], f.byte(61.1));
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[6]) < 50'000);
  // Two reads for the +30 target, then the next target from the true center.
  CHECK(s.calls.size() >= 3u);
  const auto count = uint64_t(2.0 * f.rate);
  const auto decoded = [&](uint64_t offset) {
    const std::vector<uint8_t> bytes(f.bytes.begin() + int64_t(offset),
                                     f.bytes.begin() + int64_t(offset + count));
    auto window = decode_window(bytes, kSid, kAudio, f.at(90));
    CHECK(window.has_value());
    return *window;
  };
  const auto cut = decoded(s.calls[0].offset), whole = decoded(s.calls[1].offset);
  CHECK(cut.open_head_end_us.has_value());
  CHECK(cut.silences.empty());
  CHECK(has_near(whole.silences, f.silences[2], 50'000));
  const int64_t center = nearest(whole.silences, f.silences[2]);
  // The next target is 30 s after the true center, whatever the byte estimate.
  const auto middle = [](const WindowResult &w) {
    return w.first_us + (w.last_us - w.first_us) / 2;
  };
  const double cut_byte = double(s.calls[0].offset) + double(count) / 2;
  const double whole_byte = double(s.calls[1].offset) + double(count) / 2;
  const double rate =
      std::clamp((cut_byte - whole_byte) * 1e6 / double(middle(cut) - middle(whole)), 0.5 * f.rate,
                 1.5 * f.rate);
  const double expected = cut_byte + double(center + 30 * S - middle(cut)) / 1e6 * rate;
  const double next = double(s.calls[2].offset) + double(s.calls[2].count) / 2;
  CHECK(std::fabs(next - expected) < 0.02 * f.rate);
}

void walk_gives_up_after_four_locate_attempts() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.map = [&](uint64_t) { return f.byte(30); }; // Every window holds the same far media.
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.source_length = uint64_t(1) << 40;
  auto result = run(r, s);
  CHECK(!result.has_end);
  // +30 and +15 are unlocated after four attempts each; the walk then extends.
  CHECK_EQ(s.calls.size(), 16u);
  CHECK(result.reason == KIRINO_WALK_GRID_ENDED);
}

void walk_reuses_a_cached_window() {
  const auto &f = base();
  Script one;
  one.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  auto single = run(r, one);
  CHECK(single.has_end);
  Script two;
  two.f = &f;
  // A close older anchor shares its grid points: answered from decoded windows.
  std::vector<int64_t> pair{f.silences[0], f.silences[0] - 100'000};
  auto rr = request(f, pair, f.silences[0], f.byte(60));
  rr.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  auto both = run(rr, two);
  CHECK(both.has_end);
  CHECK_EQ(two.calls.size(), one.calls.size());
}

void target_past_source_length_ends_the_walk() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.at(165)};
  auto r = request(f, anchors, f.at(165), f.byte(165));
  auto result = run(r, s);
  CHECK(s.calls.empty());
  CHECK(result.reason == KIRINO_WALK_SOURCE_ENDED);
}

void budget_stops_at_64_reads() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.map = [&](uint64_t) { return f.byte(30); };
  std::vector<int64_t> anchors;
  for (int n = 0; n < 40; ++n)
    anchors.push_back(f.silences[3] - n * S);
  auto r = request(f, anchors, f.silences[3], f.byte(105));
  r.source_length = uint64_t(1) << 40;
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  auto result = run(r, s);
  CHECK(result.reason == KIRINO_WALK_BUDGET_EXHAUSTED);
  CHECK_EQ(result.reads, 64u);
  CHECK_EQ(s.calls.size(), 64u);
}

void budget_stops_at_256_mib() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.override = [](size_t, uint64_t, size_t count, uint8_t *out, size_t *received) {
    std::memset(out, 0, count);
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.bytes_per_second = 40.0 * 1024 * 1024;
  r.source_length = uint64_t(1) << 40;
  auto result = run(r, s);
  CHECK(result.reason == KIRINO_WALK_BUDGET_EXHAUSTED);
  CHECK_EQ(result.reads, 3u);
  CHECK_EQ(result.bytes, 3u * 80 * 1024 * 1024);
}

// Anchors whose +30 s targets are silence-free and located on their only read.
// The first read is 2 s and the seven after it 1.5 s, so against position 61.5
// they spend 12.5 s of the 15 s floor. Each +15 s target is behind the position.
std::vector<int64_t> anchors_spending_the_limit(const Fixture &f) {
  std::vector<int64_t> anchors{f.at(62.5) - 30 * S};
  for (int n = 64; n <= 70; ++n)
    anchors.push_back(f.at(n) - 30 * S);
  return anchors;
}

void a_silence_retry_is_not_refused_by_the_transfer_limit() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // Stop after the retry, so that the walk does not go on to the next target.
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    if (call == 10)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + offset, count);
    *received = count;
    return KIRINO_OK;
  };
  auto anchors = anchors_spending_the_limit(f);
  // The 1.5 s window around this target ends inside the silence of 74.5 to 75.5.
  const int64_t target = f.at(74.45);
  anchors.push_back(target - 30 * S);
  auto r = request(f, anchors, f.at(61.5), f.byte(61.5));
  auto result = run(r, s);
  CHECK_EQ(s.calls.size(), 11u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[1]) < 50'000);
  // The retry read only new bytes, and those bytes pass the transfer limit.
  CHECK(s.calls[9].offset >= s.calls[8].offset + s.calls[8].count);
  uint64_t through_retry = 0;
  for (size_t n = 0; n < 10; ++n)
    through_retry += s.calls[n].count;
  CHECK(through_retry > uint64_t(15 * f.rate));
  CHECK(s.calls[9].offset + s.calls[9].count - r.position_byte < uint64_t(15 * f.rate));
}

void a_prediction_retry_is_still_limited() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // The window for the last target holds earlier media and no silence.
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    const uint64_t from = call == 8 ? f.byte(69.5) - count / 2 : offset;
    std::memcpy(out, f.bytes.data() + from, count);
    *received = count;
    return KIRINO_OK;
  };
  auto anchors = anchors_spending_the_limit(f);
  anchors.push_back(f.at(71) - 30 * S);
  auto r = request(f, anchors, f.at(61.5), f.byte(61.5));
  auto result = run(r, s);
  CHECK(result.reason == KIRINO_WALK_BUDGET_EXHAUSTED);
  CHECK(!result.has_end);
  CHECK_EQ(s.calls.size(), 9u);
}

void a_silence_retry_still_counts_toward_the_read_budget() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // The 64th window ends inside the silence of 59.5 to 60.5, and every later
  // target is at or past that silence, so its retry would be the 65th read.
  s.override = [&](size_t call, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    const uint64_t from = call == 63 ? f.byte(60.1) - count : offset;
    std::memcpy(out, f.bytes.data() + from, count);
    *received = count;
    return KIRINO_OK;
  };
  // A first target far ahead keeps the transfer limit out of reach.
  std::vector<int64_t> anchors{f.at(162) - 30 * S};
  for (int n = 3; n <= 56; ++n)
    anchors.push_back(f.at(n) - 30 * S);
  for (int n = 62; n <= 72; ++n)
    anchors.push_back(f.at(n) - 30 * S);
  auto r = request(f, anchors, f.at(2), f.byte(2));
  auto result = run(r, s);
  CHECK(result.reason == KIRINO_WALK_BUDGET_EXHAUSTED);
  CHECK_EQ(result.reads, 64u);
  CHECK_EQ(s.calls.size(), 64u);
  CHECK(!result.has_end);
}

void a_retry_requests_only_bytes_it_does_not_hold() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.at(62)};
  auto r = request(f, anchors, f.at(62), f.byte(62));
  r.bytes_per_second = f.rate * 0.95;
  auto result = run(r, s);
  CHECK(s.calls.size() >= 2u);
  CHECK_EQ(result.reads, uint32_t(s.calls.size()));
  auto &a = s.calls[0];
  auto &b = s.calls[1];
  CHECK(b.offset + b.count <= a.offset || b.offset >= a.offset + a.count);
  const auto hull = std::max(a.offset + a.count, b.offset + b.count) - std::min(a.offset, b.offset);
  CHECK(hull < a.count * 2);
  uint64_t total = 0;
  for (const auto &c : s.calls)
    total += c.count;
  CHECK_EQ(result.bytes, total);
}

void a_second_miss_uses_the_rate_between_two_windows() {
  const auto &f = base();
  Script s;
  s.f = &f;
  const uint64_t knee = f.byte(70);
  // Past the knee, one virtual byte covers two real bytes. Windows are real
  // contiguous media, so their middle times follow the real rate.
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.source_length = uint64_t(1) << 40;
  // Stop the walk right after the third read of the first target.
  s.override = [&, knee](size_t call, uint64_t offset, size_t count, uint8_t *out,
                         size_t *received) {
    if (call == 3)
      return KIRINO_IO_ERROR;
    const uint64_t real = offset <= knee ? offset : knee + (offset - knee) * 2;
    std::memcpy(out, f.bytes.data() + real, count);
    *received = count;
    return KIRINO_OK;
  };
  auto result = run(r, s);
  CHECK_EQ(s.calls.size(), 4u);
  CHECK(result.reason == KIRINO_WALK_READ_FAILED);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - f.silences[2]) < 50'000);

  // Two windows under 1 s apart: known points alone would fall back to
  // bytes_per_second, so the third read shows the rate between the windows.
  Script close;
  close.f = &f;
  const uint64_t starts[] = {f.byte(80), f.byte(80.5)};
  close.override = [&](size_t call, uint64_t, size_t count, uint8_t *out, size_t *received) {
    if (call == 2)
      return KIRINO_IO_ERROR;
    std::memcpy(out, f.bytes.data() + starts[call], count);
    *received = count;
    return KIRINO_OK;
  };
  auto request_close = request(f, anchors, f.silences[0], f.byte(60));
  request_close.source_length = uint64_t(1) << 40;
  run(request_close, close);
  CHECK_EQ(close.calls.size(), 3u);
  const auto center = [](const Call &c) { return double(c.offset) + double(c.count) / 2; };
  const auto target = f.silences[0] + 30 * S;
  const auto first_window =
      decode_window({f.bytes.data() + starts[0], close.calls[0].count}, kSid, kAudio, target);
  const auto second_window =
      decode_window({f.bytes.data() + starts[1], close.calls[1].count}, kSid, kAudio, target);
  CHECK(first_window.has_value());
  CHECK(second_window.has_value());
  const auto middle = [](const WindowResult &w) {
    return w.first_us + (w.last_us - w.first_us) / 2;
  };
  const double slope = (center(close.calls[1]) - center(close.calls[0])) * 1e6 /
                       double(middle(*second_window) - middle(*first_window));
  const double expected =
      center(close.calls[1]) +
      double(target - middle(*second_window)) / 1e6 * std::clamp(slope, 0.5 * f.rate, 1.5 * f.rate);
  CHECK(std::fabs(center(close.calls[2]) - expected) < 0.3 * f.rate);
}

void walk_never_exceeds_a_continuous_read() {
  const auto &f = base();
  Script s;
  s.f = &f;
  s.override = [](size_t, uint64_t, size_t count, uint8_t *out, size_t *received) {
    std::memset(out, 0, count);
    *received = count;
    return KIRINO_OK;
  };
  // Zero windows are unlocated with one read, and neighbouring grid points
  // request overlapping bytes, so transfer grows faster than the distance.
  std::vector<int64_t> anchors;
  for (int n = 0; n < 15; ++n)
    anchors.push_back(f.at(60) - (15 + n) * S);
  auto r = request(f, anchors, f.at(60), f.byte(60));
  r.search_effort = KIRINO_COMMERCIAL_SEARCH_THOROUGH;
  auto result = run(r, s);
  CHECK(result.reason == KIRINO_WALK_BUDGET_EXHAUSTED);
  uint64_t furthest = 0, total = 0;
  for (const auto &c : s.calls) {
    furthest = std::max(furthest, c.offset + c.count);
    total += c.count;
  }
  CHECK_EQ(result.bytes, total);
  CHECK(total <= std::max<uint64_t>(furthest - f.byte(60), uint64_t(15 * f.rate)));
}

void a_missed_window_predicts_later_targets() {
  const auto &f = base();
  Script s;
  s.f = &f;
  const uint64_t fixed = f.byte(81) - uint64_t(1 * f.rate);
  size_t calls_for_90 = 4;
  s.map = [&, fixed](uint64_t offset) { return s.calls.size() <= calls_for_90 ? fixed : offset; };
  std::vector<int64_t> anchors{f.at(61)}; // Off-silence: targets 91 and 76.
  auto r = request(f, anchors, f.at(61), f.byte(61));
  auto result = run(r, s);
  (void)result;
  CHECK(s.calls.size() >= 5u);
  // Target 91 spent four attempts. Target 76 lies between the position (61 s)
  // and the last missed window, whose decoded time is 81 s.
  const auto &last = s.calls[3];
  const double last_byte = double(last.offset) + double(last.count) / 2;
  const double position = double(f.byte(61));
  const double expected = position + (last_byte - position) * ((76.0 - 61.0) / (81.0 - 61.0));
  const auto &next = s.calls[4];
  const double center = double(next.offset) + double(next.count) / 2;
  CHECK(std::fabs(center - expected) < f.rate);
}

void silences_in_a_missed_window_are_reused() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.at(61)}; // Targets 91 then 76.
  auto r = request(f, anchors, f.at(61), f.byte(61));
  r.bytes_per_second = f.rate * 0.5; // The first window lands near 76 and misses 91.
  run(r, s);
  CHECK(!s.calls.empty());
  const auto real76 = double(f.byte(76));
  const auto in = [&](const Call &c) {
    return std::fabs(double(c.offset) + double(c.count) / 2 - real76) < 1.5 * f.rate;
  };
  CHECK(in(s.calls[0]));
  for (size_t n = 1; n < s.calls.size(); ++n)
    CHECK(!in(s.calls[n]));
}

void invalid_limits_are_rejected() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.at(60)};
  auto reader = s.reader();
  KirinoCommercialWalkResult result{};
  auto r = request(f, anchors, f.at(60), f.byte(60));
  r.probe_window_ms = 1000;
  CHECK_EQ(kirino_commercial_walk(&r, &reader, &result), KIRINO_UNSUPPORTED);
  r.probe_window_ms = 5000;
  CHECK_EQ(kirino_commercial_walk(&r, &reader, &result), KIRINO_UNSUPPORTED);
  r.probe_window_ms = 2000;
  r.search_effort = KirinoCommercialSearchEffort(77);
  CHECK_EQ(kirino_commercial_walk(&r, &reader, &result), KIRINO_UNSUPPORTED);
  CHECK(s.calls.empty());
}

void a_silence_near_an_uncovered_target_is_a_hit() {
  const auto &f = base();
  // The 0.4 s off-grid silence ends at off_grid[1]; audio stops 0.2 s before
  // the target, 0.3 s after the silence, so the audio does not cover the target.
  const int64_t silence_end = f.off_grid[1];
  const int64_t target = silence_end + 300'000;
  const double target_s = double(target - f.base_us) / S;
  // Pick the longest slice whose audio still stops 0.15-0.3 s before the target.
  auto probe_bytes = [&](uint64_t end) {
    auto begin = f.byte(target_s) - uint64_t(1.0 * f.rate);
    return std::vector<uint8_t>(f.bytes.begin() + int64_t(begin), f.bytes.begin() + int64_t(end));
  };
  std::optional<uint64_t> cut;
  for (uint64_t end = f.byte(target_s - 1.0) + uint64_t(0.6 * f.rate); end < f.byte(target_s);
       end += 20 * 188) {
    auto w = decode_window(probe_bytes(end), kSid, kAudio, target);
    if (w && w->last_us <= target - 150'000 && w->last_us >= target - 300'000)
      cut = end;
  }
  CHECK(cut.has_value());
  auto window = decode_window(probe_bytes(*cut), kSid, kAudio, target);
  CHECK(window.has_value());
  CHECK(target > window->last_us + 100'000);
  CHECK(has_near(window->silences, silence_end - 200'000, 50'000));
  Script s;
  s.f = &f;
  const uint64_t limit = *cut;
  s.override = [&f, limit](size_t, uint64_t offset, size_t count, uint8_t *out, size_t *received) {
    auto pad = nulls(count + 188);
    std::memcpy(out, pad.data(), count);
    if (offset < limit) {
      auto have = std::min<uint64_t>(count, limit - offset);
      std::memcpy(out, f.bytes.data() + offset, size_t(have));
    }
    *received = count;
    return KIRINO_OK;
  };
  std::vector<int64_t> anchors{target - 30 * S};
  auto r = request(f, anchors, target - 30 * S, f.byte(target_s - 30));
  auto result = run(r, s);
  // One read for +30 is the hit. Its follow-ups lie past the source.
  CHECK_EQ(s.calls.size(), 1u);
  CHECK(result.has_end);
  CHECK(std::llabs(result.end_us - (silence_end - 200'000)) < 50'000);
}

void a_target_between_known_points_is_interpolated() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.at(2)}; // Targets 32 and 17: no silences.
  auto r = request(f, anchors, f.at(2), f.byte(2));
  r.bytes_per_second = f.rate * 0.7; // Wrong enough that bps alone mispredicts 17.
  run(r, s);
  CHECK(s.calls.size() >= 2u);
  const auto expected = double(f.byte(17));
  // A long-spot probe can follow the interpolated +15 point.
  const auto interpolated = std::find_if(
      s.calls.begin(), s.calls.end(), [&](const auto &read) { return read.offset < f.byte(19); });
  CHECK(interpolated != s.calls.end());
  const double center = double(interpolated->offset) + double(interpolated->count) / 2;
  CHECK(std::fabs(center - expected) < 0.5 * f.rate);
}

size_t window_size(const Fixture &f, double seconds) { return size_t(seconds * f.rate); }

void first_read_location_shortens_the_next_window() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  run(r, s);
  CHECK(s.calls.size() >= 2u);
  CHECK_EQ(s.calls[0].count, window_size(f, 2.0));
  CHECK_EQ(s.calls[1].count, window_size(f, 1.5));
}

void a_retry_restores_the_window() {
  const auto &f = base();
  Script s;
  s.f = &f;
  // Read 1 is located; read 2 is answered with far media and misses; the retry
  // is disjoint and full size.
  s.map = [&](uint64_t offset) { return s.calls.size() == 2 ? f.byte(130) : offset; };
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.source_length = uint64_t(1) << 40;
  run(r, s);
  CHECK(s.calls.size() >= 3u);
  CHECK_EQ(s.calls[0].count, window_size(f, 2.0));
  CHECK_EQ(s.calls[1].count, window_size(f, 1.5));
  CHECK_EQ(s.calls[2].count, window_size(f, 2.0));
}

void shortened_window_is_never_below_1500ms() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  r.probe_window_ms = 1500;
  run(r, s);
  CHECK(s.calls.size() >= 2u);
  CHECK_EQ(s.calls[0].count, window_size(f, 1.5));
  CHECK_EQ(s.calls[1].count, window_size(f, 1.5));
}

void the_result_gives_the_byte_of_the_end() {
  const auto &f = base();
  Script s;
  s.f = &f;
  std::vector<int64_t> anchors{f.silences[0]};
  auto r = request(f, anchors, f.silences[0], f.byte(60));
  auto result = run(r, s);
  CHECK(result.has_end);
  CHECK(result.has_end_byte);
  CHECK(std::fabs(double(result.end_byte) - double(f.byte(150))) < 2 * f.rate);
}
} // namespace

int main() {
  int failures = 0;
#define RUN(test)                                                                                  \
  do {                                                                                             \
    try {                                                                                          \
      test();                                                                                      \
    } catch (const std::exception &error) {                                                        \
      std::cerr << #test << ": " << error.what() << '\n';                                          \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (false)
  RUN(window_reports_audio_range_and_silences);
  RUN(window_times_follow_a_pts_wrap);
  RUN(window_starting_mid_packet_still_decodes);
  RUN(window_without_audio_is_empty);
  RUN(drain_recovers_the_last_decoded_silence);
  RUN(window_decodes_only_the_requested_pid);
  RUN(window_after_a_pid_change_uses_the_first_audio);
  RUN(window_with_192_byte_packets_decodes);
  RUN(window_in_a_30_mbps_stream_decodes);
  RUN(window_without_pmt_is_unlocated_without_retry);
  RUN(a_target_behind_the_position_reads_nothing);
  RUN(transfer_limit_has_a_15s_floor);
  RUN(source_change_and_cancel_are_not_retried);
  RUN(reader_failure_is_read_failed);
  RUN(a_verified_middle_boundary_prevents_a_terminal_overskip);
  RUN(a_fresh_end_stops_a_strong_grid_at_an_observed_boundary);
  RUN(a_ten_second_spot_requires_complete_reads_on_the_selected_audio);
  RUN(a_long_opening_and_a_split_fade_use_the_selected_audio);
  RUN(marker_checks_reuse_multiple_complete_audio_windows);
  RUN(a_marker_reuses_overlapping_retry_bytes_and_rejects_partial_data);
  RUN(an_extension_waits_for_the_whole_end_marker_interval);
  RUN(a_request_can_limit_the_walked_anchors);
  RUN(a_pair_needs_audio_on_both_sides_of_each_empty_point);
  RUN(a_fresh_end_retries_a_discontinuous_window_head_with_a_small_tail);
  RUN(unavailable_fresh_confirmation_preserves_or_invalidates_the_end);
  RUN(an_unverified_event_does_not_move_a_terminal_landing);
  RUN(a_short_step_past_a_verified_boundary_keeps_that_boundary);
  RUN(an_unavailable_end_confirmation_respects_the_source_status);
  RUN(walk_reads_only_the_predicted_windows);
  RUN(a_short_pause_in_the_same_scene_does_not_extend_a_break);
  RUN(a_short_end_with_a_picture_cut_is_kept);
  RUN(a_short_end_with_no_decodable_video_is_kept);
  RUN(a_scene_lead_in_failure_keeps_only_current_source_evidence);
  RUN(walk_corrects_a_wrong_byte_prediction);
  RUN(a_low_rate_estimate_still_reaches_the_last_silence);
  RUN(window_ending_in_a_silence_reports_where_it_began);
  RUN(a_window_ending_in_a_silence_is_read_once_more);
  RUN(open_silence_starting_over_600ms_before_the_target_is_read_again);
  RUN(overlapping_retries_finish_a_silence_without_another_read);
  RUN(a_window_opening_inside_a_silence_is_read_earlier);
  RUN(a_head_silence_is_not_reported_as_a_silence);
  RUN(a_head_silence_far_from_the_target_does_not_cost_a_read);
  RUN(a_window_inside_a_silence_uses_the_tail_rule);
  RUN(the_next_anchor_is_the_true_center_after_a_head_retry);
  RUN(walk_gives_up_after_four_locate_attempts);
  RUN(walk_reuses_a_cached_window);
  RUN(target_past_source_length_ends_the_walk);
  RUN(budget_stops_at_64_reads);
  RUN(budget_stops_at_256_mib);
  RUN(a_silence_retry_is_not_refused_by_the_transfer_limit);
  RUN(a_prediction_retry_is_still_limited);
  RUN(a_silence_retry_still_counts_toward_the_read_budget);
  RUN(a_retry_requests_only_bytes_it_does_not_hold);
  RUN(a_second_miss_uses_the_rate_between_two_windows);
  RUN(walk_never_exceeds_a_continuous_read);
  RUN(a_missed_window_predicts_later_targets);
  RUN(silences_in_a_missed_window_are_reused);
  RUN(invalid_limits_are_rejected);
  RUN(a_silence_near_an_uncovered_target_is_a_hit);
  RUN(a_target_between_known_points_is_interpolated);
  RUN(first_read_location_shortens_the_next_window);
  RUN(a_retry_restores_the_window);
  RUN(shortened_window_is_never_below_1500ms);
  RUN(the_result_gives_the_byte_of_the_end);
#undef RUN
  if (failures)
    return 1;
  std::cout << "commercial probe tests passed\n";
  return 0;
}
