// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "commercial/silence.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <kirino/commercial.h>
#include <memory>
#include <vector>

namespace {
constexpr int32_t kRate = 48000;

struct Detector {
  KirinoCommercialDetector *raw = nullptr;

  Detector() { CHECK_EQ(kirino_commercial_detector_create(&raw), KIRINO_OK); }

  ~Detector() { kirino_commercial_detector_release(raw); }

  Detector(const Detector &) = delete;
  Detector &operator=(const Detector &) = delete;
};

double amplitude(double dbfs) { return std::pow(10.0, dbfs / 20); }

// One channel of 1 kHz tone with the given peak.
std::vector<float> tone(size_t samples, double dbfs, int rate = kRate) {
  std::vector<float> out(samples);
  for (size_t n = 0; n < samples; ++n)
    out[n] = float(amplitude(dbfs) * std::sin(2 * M_PI * 1000.0 * double(n) / rate));
  // Pin the peak so the level is exact whatever the phase.
  out[0] = float(amplitude(dbfs));
  return out;
}

struct Frame {
  std::vector<std::vector<uint8_t>> data;
  std::vector<KirinoPlaneView> planes;
  KirinoFrameView view{};
  Frame() = default;
  Frame(const Frame &) = delete;
};

// Builds a frame at start_us from per-channel f32 samples.
std::unique_ptr<Frame> make(int64_t start_us, const std::vector<std::vector<float>> &channels,
                            KirinoSampleFormat format = KIRINO_SAMPLE_F32, bool planar = true,
                            int rate = kRate) {
  auto f = std::make_unique<Frame>();
  const size_t count = channels[0].size();
  auto convert = [&](float v, std::vector<uint8_t> &out) {
    auto put = [&](auto x) {
      auto *p = reinterpret_cast<const uint8_t *>(&x);
      out.insert(out.end(), p, p + sizeof x);
    };
    switch (format) {
    case KIRINO_SAMPLE_S16:
      put(int16_t(std::lround(v * 32767)));
      break;
    default:
      put(v);
      break;
    }
  };
  if (planar) {
    for (auto &channel : channels) {
      f->data.emplace_back();
      for (float v : channel)
        convert(v, f->data.back());
    }
  } else {
    f->data.emplace_back();
    for (size_t n = 0; n < count; ++n)
      for (auto &channel : channels)
        convert(channel[n], f->data.back());
  }
  for (auto &d : f->data)
    f->planes.push_back({d.data(), d.size(), int32_t(d.size())});
  auto &v = f->view;
  v.kind = KIRINO_MEDIA_AUDIO;
  v.pts = {start_us * rate / 1'000'000, rate, 0, true};
  v.sample_rate = rate;
  v.channels = int32_t(channels.size());
  v.sample_count = int32_t(count);
  v.sample_format = format;
  v.planar = planar;
  v.planes = f->planes.data();
  v.plane_count = f->planes.size();
  return f;
}

// Feeds one mono timeline of segments {duration_ms, dbfs}, 10 ms frames.
void feed_segments(Detector &d, int64_t &at_us, const std::vector<std::pair<int, double>> &segments,
                   KirinoSampleFormat format = KIRINO_SAMPLE_F32, bool planar = true) {
  for (auto [ms, dbfs] : segments)
    for (int n = 0; n < ms / 10; ++n) {
      auto frame = make(at_us, {tone(kRate / 100, dbfs)}, format, planar);
      kirino_commercial_detector_feed_audio(d.raw, &frame->view);
      at_us += 10000;
    }
}

std::vector<int64_t> anchors(const Detector &d, int64_t position_us) {
  int64_t out[16];
  auto n = kirino_commercial_detector_anchors(d.raw, position_us, out, 16);
  return {out, out + n};
}

// 1 s of -20 dBFS, the given silence, 1 s of -20 dBFS.
size_t anchors_after(int silence_ms, double silence_dbfs,
                     KirinoSampleFormat format = KIRINO_SAMPLE_F32, bool planar = true) {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}, {silence_ms, silence_dbfs}, {1000, -20}}, format, planar);
  return anchors(d, at).size();
}

// A silence of silence_us starting phase_us after a 5 ms grid line, fed in
// frames of frame_samples (1024 is an AAC frame).
size_t anchors_at_phase(int64_t silence_us, int64_t phase_us, size_t frame_samples) {
  Detector d;
  const int64_t loud_us = 1'000'000 + phase_us, total_us = loud_us + silence_us + 1'000'000;
  const size_t total = size_t(total_us * kRate / 1'000'000);
  std::vector<float> all(total);
  const size_t from = size_t(loud_us * kRate / 1'000'000),
               to = size_t((loud_us + silence_us) * kRate / 1'000'000);
  auto loud = tone(total, -20), quiet = tone(total, -60);
  for (size_t n = 0; n < total; ++n)
    all[n] = n >= from && n < to ? quiet[n] : loud[n];
  for (size_t at = 0; at < total; at += frame_samples) {
    auto end = std::min(total, at + frame_samples);
    auto frame = make(int64_t(at) * 1'000'000 / kRate, {{all.begin() + at, all.begin() + end}});
    kirino_commercial_detector_feed_audio(d.raw, &frame->view);
  }
  return anchors(d, total_us).size();
}
} // namespace

void silence_of_150ms_is_found_at_every_phase() {
  for (int64_t phase_ms = 0; phase_ms < 5; ++phase_ms)
    for (size_t frame : {size_t(480), size_t(1024)})
      CHECK_EQ(anchors_at_phase(150000, phase_ms * 1000, frame), 1u);
}

void silence_of_140ms_is_rejected_at_every_phase() {
  for (int64_t phase_ms = 0; phase_ms < 5; ++phase_ms)
    for (size_t frame : {size_t(480), size_t(1024)})
      CHECK_EQ(anchors_at_phase(140000, phase_ms * 1000, frame), 0u);
}

void silence_of_150ms_is_reported_at_its_center() {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}, {150, -60}, {1000, -20}});
  auto found = anchors(d, at);
  CHECK_EQ(found.size(), 1u);
  CHECK_LE(std::llabs(found[0] - 1075000), 20000);
}

void silence_of_100ms_is_not_reported() { CHECK_EQ(anchors_after(100, -60), 0u); }

void threshold_is_minus_55_dbfs() {
  CHECK_EQ(anchors_after(200, -54), 0u);
  CHECK_EQ(anchors_after(200, -56), 1u);
}

void one_loud_channel_prevents_silence() {
  for (bool loud : {false, true}) {
    Detector d;
    int64_t at = 0;
    for (auto [ms, dbfs] :
         std::vector<std::pair<int, double>>{{1000, -20}, {200, -60}, {1000, -20}})
      for (int n = 0; n < ms / 10; ++n) {
        auto right = loud && dbfs == -60 ? tone(kRate / 100, -20) : tone(kRate / 100, dbfs);
        auto frame = make(at, {tone(kRate / 100, dbfs), right});
        kirino_commercial_detector_feed_audio(d.raw, &frame->view);
        at += 10000;
      }
    CHECK_EQ(anchors(d, at).size(), loud ? 0u : 1u);
  }
}

void s16_and_interleaved_match_f32() {
  CHECK_EQ(anchors_after(200, -60, KIRINO_SAMPLE_S16), 1u);
  CHECK_EQ(anchors_after(200, -54, KIRINO_SAMPLE_S16), 0u);
  CHECK_EQ(anchors_after(200, -60, KIRINO_SAMPLE_F32, false), 1u);
  // Interleaved stereo with one loud channel is not silent.
  Detector d;
  int64_t at = 0;
  for (int n = 0; n < 200; ++n) {
    auto frame =
        make(at, {tone(kRate / 100, -60), tone(kRate / 100, n < 100 || n >= 120 ? -20 : -60)},
             KIRINO_SAMPLE_S16, false);
    kirino_commercial_detector_feed_audio(d.raw, &frame->view);
    at += 10000;
  }
  CHECK_EQ(anchors(d, at).size(), 1u);
}

void pts_gap_over_40ms_ends_the_silence() {
  // Two 100 ms silences make one 200 ms silence unless a gap separates them.
  for (int64_t gap_us : {0, 20000, 60000}) {
    Detector d;
    int64_t at = 0;
    feed_segments(d, at, {{1000, -20}, {100, -60}});
    at += gap_us;
    feed_segments(d, at, {{100, -60}, {1000, -20}});
    CHECK_EQ(anchors(d, at).size(), gap_us > 40000 ? 0u : 1u);
  }
}

void channel_or_rate_change_keeps_the_open_silence() {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}});
  for (int n = 0; n < 10; ++n) { // 5.1 silence, 100 ms
    auto frame = make(at, std::vector<std::vector<float>>(6, tone(kRate / 100, -60)));
    kirino_commercial_detector_feed_audio(d.raw, &frame->view);
    at += 10000;
  }
  for (int n = 0; n < 10; ++n) { // stereo at 44.1 kHz, 100 ms
    auto frame = make(at, std::vector<std::vector<float>>(2, tone(441, -60, 44100)),
                      KIRINO_SAMPLE_F32, true, 44100);
    kirino_commercial_detector_feed_audio(d.raw, &frame->view);
    at += 10000;
  }
  feed_segments(d, at, {{1000, -20}});
  auto found = anchors(d, at);
  CHECK_EQ(found.size(), 1u);
  CHECK_LE(std::llabs(found[0] - 1100000), 20000);
}

void unusable_frames_are_ignored() {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}, {200, -60}});
  auto frame = make(at, {tone(kRate / 100, -20)});
  frame->view.pts.valid = false;
  kirino_commercial_detector_feed_audio(d.raw, &frame->view);
  frame->view.pts.valid = true;
  frame->view.sample_format = KIRINO_SAMPLE_UNKNOWN;
  kirino_commercial_detector_feed_audio(d.raw, &frame->view);
  kirino_commercial_detector_feed_audio(d.raw, nullptr);
  feed_segments(d, at, {{1000, -20}});
  CHECK_EQ(anchors(d, at).size(), 1u);
}

void anchors_are_newest_first_within_45s() {
  Detector d;
  int64_t at = 0;
  for (int64_t second : {10, 40, 70}) {
    int64_t target = second * 1'000'000 - 100000;
    // Loud up to the silence, then 200 ms of silence, using 100 ms frames.
    while (at < target) {
      auto frame = make(at, {tone(kRate / 10, -20)});
      kirino_commercial_detector_feed_audio(d.raw, &frame->view);
      at += 100000;
    }
    for (int n = 0; n < 2; ++n) {
      auto frame = make(at, {tone(kRate / 10, -60)});
      kirino_commercial_detector_feed_audio(d.raw, &frame->view);
      at += 100000;
    }
  }
  auto frame = make(at, {tone(kRate / 10, -20)});
  kirino_commercial_detector_feed_audio(d.raw, &frame->view);
  auto found = anchors(d, 71'000'000);
  CHECK_EQ(found.size(), 2u);
  CHECK_LE(std::llabs(found[0] - 70'000'000), 20000);
  CHECK_LE(std::llabs(found[1] - 40'000'000), 20000);
  CHECK_EQ(anchors(d, 71'000'000 - 1).size(), 2u);
  int64_t one[1];
  CHECK_EQ(kirino_commercial_detector_anchors(d.raw, 71'000'000, one, 1), 1u);
  CHECK_EQ(anchors(d, 5'000'000).size(), 0u); // Nothing is later than the position.
}

void history_keeps_120s() {
  using namespace kirino::commercial;
  SilenceHistory h;
  int64_t out[8];
  for (int64_t s : {0, 50, 100, 130})
    h.add({s * 1'000'000, 200000, 0});
  // 0 is more than 120 s before the newest.
  CHECK_EQ(h.size(), 3u);
  CHECK_EQ(h.anchors(130'000'000, 200'000'000, out, 8), 3u);
  CHECK_EQ(out[2], 50'000'000);
  // The same silence heard again after a seek is one entry.
  h.add({130'010'000, 200000, 1});
  CHECK_EQ(h.size(), 3u);
}

void begin_range_keeps_anchors() {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}, {200, -60}, {1000, -20}});
  kirino_commercial_detector_begin_range(d.raw);
  CHECK_EQ(anchors(d, at).size(), 1u);
  // A silence cut by a seek has no known end and is not recorded.
  feed_segments(d, at, {{1000, -60}});
  kirino_commercial_detector_begin_range(d.raw);
  CHECK_EQ(anchors(d, at).size(), 1u);
}

void reset_clears_anchors() {
  Detector d;
  int64_t at = 0;
  feed_segments(d, at, {{1000, -20}, {200, -60}, {1000, -20}});
  kirino_commercial_detector_reset(d.raw);
  CHECK_EQ(anchors(d, at).size(), 0u);
}

int main() {
  try {
    silence_of_150ms_is_reported_at_its_center();
    silence_of_150ms_is_found_at_every_phase();
    silence_of_140ms_is_rejected_at_every_phase();
    silence_of_100ms_is_not_reported();
    threshold_is_minus_55_dbfs();
    one_loud_channel_prevents_silence();
    s16_and_interleaved_match_f32();
    pts_gap_over_40ms_ends_the_silence();
    channel_or_rate_change_keeps_the_open_silence();
    unusable_frames_are_ignored();
    anchors_are_newest_first_within_45s();
    history_keeps_120s();
    begin_range_keeps_anchors();
    reset_clears_anchors();
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
