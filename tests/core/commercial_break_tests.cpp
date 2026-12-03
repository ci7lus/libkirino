// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <kirino/commercial.h>
#include <limits>
#include <vector>

namespace {
constexpr KirinoCommercialScope scope{7, 1, 2};

struct Detector {
  KirinoCommercialDetector *raw = nullptr;
  int rate = 48000, channels = 2;
  int64_t sample = 0, pts_offset_us = 0;

  Detector() {
    CHECK_EQ(kirino_commercial_detector_create(&raw), KIRINO_OK);
    kirino_commercial_detector_configure_notifications(raw, true, scope.generation);
  }

  ~Detector() { kirino_commercial_detector_release(raw); }

  void feed(size_t count, double left, double right, size_t chunk = 1024,
            KirinoCommercialScope admission = scope, KirinoSampleFormat format = KIRINO_SAMPLE_F64,
            bool planar = false) {
    for (size_t at = 0; at < count;) {
      const auto n = std::min(chunk, count - at);
      size_t width = format == KIRINO_SAMPLE_F64   ? 8
                     : format == KIRINO_SAMPLE_S16 ? 2
                     : format == KIRINO_SAMPLE_U8  ? 1
                                                   : 4;
      std::vector<uint8_t> bytes(n * width * channels);
      auto put = [&](size_t index, double v) {
        auto copy = [&](auto x) { std::memcpy(bytes.data() + index * width, &x, sizeof x); };
        switch (format) {
        case KIRINO_SAMPLE_F64:
          copy(v);
          break;
        case KIRINO_SAMPLE_F32:
          copy(float(v));
          break;
        case KIRINO_SAMPLE_S16:
          copy(int16_t(std::lround(v * 32767)));
          break;
        case KIRINO_SAMPLE_S32:
          copy(int32_t(std::llround(v * 2147483647)));
          break;
        default:
          copy(uint8_t(std::lround(v * 128 + 128)));
          break;
        }
      };
      for (size_t j = 0; j < n; ++j)
        for (int ch = 0; ch < channels; ++ch)
          put(planar ? ch * n + j : channels * j + ch, ch == 0 ? left : right);
      KirinoPlaneView planes[2]{{bytes.data(), planar ? n * width : bytes.size(), 0},
                                {bytes.data() + n * width, n * width, 0}};
      KirinoFrameView f{};
      f.kind = KIRINO_MEDIA_AUDIO;
      f.pts = {sample, rate, 0, true};
      f.sample_rate = rate;
      if (pts_offset_us)
        f.pts = {sample * 1'000'000 / rate + pts_offset_us, 1'000'000, 0, true};
      f.channels = channels;
      f.sample_count = int32_t(n);
      f.sample_format = format;
      f.planar = planar;
      f.planes = planes;
      f.plane_count = planar ? 2 : 1;
      f.epoch = admission.native_epoch;
      kirino_commercial_detector_feed_audio_scoped(raw, &f, admission);
      sample += int64_t(n);
      at += n;
    }
  }

  void loud(double seconds = 1, double right = .1) { feed(size_t(seconds * rate), .25, right); }

  void quiet(double seconds = .5, size_t chunk = 1024) {
    feed(size_t(std::llround(seconds * rate)), 0, 0, chunk);
  }

  void warm() { loud(31); }

  std::vector<KirinoCommercialBreak> take(int64_t at = INT64_MAX,
                                          KirinoCommercialScope expected = scope) {
    KirinoCommercialBreak out[128];
    auto n = kirino_commercial_detector_take_breaks(raw, at, expected, out, 128);
    return {out, out + n};
  }
};

void exact_runs_and_playback_deadline() {
  for (size_t chunk : {size_t(1), size_t(479), size_t(1024), size_t(8192)}) {
    Detector d;
    d.warm();
    d.quiet(.4, chunk);
    d.loud(3);
    CHECK_EQ(d.take(33'999'999).size(), 0u);
    auto out = d.take(34'000'000);
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0].start_us, 31'000'000);
    CHECK_EQ(out[0].decision_us, 34'000'000);
    CHECK_EQ(d.take().size(), 0u);
  }
}

void rejects_incomplete_short_long_warmup_and_mono_equivalent() {
  for (double duration : {.399, 3.001}) {
    Detector d;
    d.warm();
    d.quiet(duration);
    d.loud(4);
    CHECK_EQ(d.take().size(), 0u);
  }
  {
    Detector d;
    d.loud(1);
    d.quiet();
    d.loud(4);
    CHECK_EQ(d.take().size(), 0u);
  }
  {
    Detector d;
    d.warm();
    d.quiet();
    d.loud(4, .25);
    CHECK_EQ(d.take().size(), 0u);
  }
  {
    Detector d;
    d.warm();
    d.quiet();
    d.quiet(4);
    CHECK_EQ(d.take().size(), 0u);
  }
  {
    Detector d;
    d.warm();
    d.quiet(3);
    d.loud(3);
    auto out = d.take();
    CHECK_EQ(out.size(), 1u);
    CHECK_EQ(out[0].decision_us, 36'100'000);
  }
}

void f70_counts_only_complete_twenty_ms_runs() {
  for (bool deep : {false, true}) {
    Detector d;
    d.warm();
    if (deep) {
      d.quiet(.3, 479);
      d.feed(4800, .001, .001);
    } else
      for (int n = 0; n < 20; ++n) {
        d.quiet(.019);
        d.feed(48, .001, .001);
      }
    d.loud(4);
    CHECK_EQ(d.take().size(), deep ? 1u : 0u);
  }
}

void long_quiet_transition_can_notify_after_mono_programme() {
  Detector d;
  d.loud(16);
  d.loud(15, .25);
  d.feed(d.rate * 4 / 5, .0008, .0008);
  d.feed(d.rate / 5, .0012, .0012);
  d.loud(3);
  CHECK_EQ(d.take(34'099'999).size(), 0u);
  const auto out = d.take(34'100'000);
  CHECK_EQ(out.size(), 1u);
  CHECK_EQ(out[0].start_us, 31'000'000);
  CHECK_EQ(out[0].decision_us, 34'100'000);
}

void long_quiet_transition_needs_observed_mono_and_stereo_change() {
  struct Case {
    double before_right, after_right, quiet_seconds, quiet_level;
    bool gap;
  };

  for (const auto &c : {Case{.1, .1, 1, .0008, false}, Case{.2475, .24, 1, .0008, false},
                        Case{.25, .1, .79, .0008, false}, Case{.25, .1, 1, .0012, false},
                        Case{.25, .1, 1, .0008, true}}) {
    Detector d;
    d.loud(31, c.before_right);
    if (c.gap) {
      d.sample += d.rate;
      d.loud(1, c.before_right);
    }
    d.feed(size_t(std::llround(c.quiet_seconds * d.rate)), c.quiet_level, c.quiet_level);
    d.loud(3, c.after_right);
    CHECK_EQ(d.take().size(), 0u);
  }
}

void fragmented_quiet_does_not_qualify_for_the_long_transition() {
  Detector d;
  d.loud(31, .25);
  for (int n = 0; n < 50; ++n) {
    d.feed(912, .0008, .0008);
    d.feed(48, .0012, .0012);
  }
  d.loud(3);
  CHECK_EQ(d.take().size(), 0u);
}

void backwards_frame_start_cannot_use_pruned_stereo_history() {
  Detector d;
  d.rate = 200;
  d.feed(3200, .25, 0, 3200);
  d.pts_offset_us = -1000;
  d.feed(1400, .25, 0, 1400);
  d.feed(1600, .25, .2475, 1600);
  d.pts_offset_us = 0;
  d.feed(1, .25, 0, 1);
  d.pts_offset_us = -7000;
  d.feed(160, .0008, .0008, 160);
  d.feed(600, .25, .1, 20);
  CHECK_EQ(d.take().size(), 0u);
}

void range_scope_toggle_and_gap_discard_pending() {
  for (int reset = 0; reset < 7; ++reset) {
    Detector d;
    d.warm();
    d.quiet();
    d.loud(.5);
    switch (reset) {
    case 0:
      kirino_commercial_detector_begin_range(d.raw);
      break;
    case 1:
      kirino_commercial_detector_reset(d.raw);
      break;
    case 2:
      kirino_commercial_detector_configure_notifications(d.raw, false, scope.generation);
      kirino_commercial_detector_configure_notifications(d.raw, true, scope.generation);
      break;
    case 3:
      d.sample += d.rate;
      break;
    case 4:
      d.sample = d.sample * 44100 / d.rate;
      d.rate = 44100;
      break;
    case 5:
      d.feed(1024, std::numeric_limits<double>::quiet_NaN(), .25);
      break;
    case 6:
      d.feed(1024, .25, .1, 1024, scope, KIRINO_SAMPLE_S16);
      break;
    }
    d.loud(4);
    CHECK_EQ(d.take().size(), 0u);
  }
  Detector d;
  d.warm();
  kirino_commercial_detector_begin_range(d.raw);
  d.quiet();
  d.loud(4);
  CHECK_EQ(d.take().size(), 0u); // The range began inside silence.
  d.quiet();
  d.loud(4);
  CHECK_EQ(d.take().size(), 1u); // Original warmup origin survives seeks.
  kirino_commercial_detector_configure_notifications(d.raw, true, 8);
  d.warm();
  d.quiet();
  d.loud(4);
  CHECK_EQ(d.take().size(), 0u); // Old worker.
}

void selection_floor_rejects_old_pcm_and_results() {
  Detector d;
  d.warm();
  d.quiet();
  d.loud(4);
  auto next = scope;
  ++next.audio_revision;
  kirino_commercial_detector_require_scope(d.raw, next);
  CHECK_EQ(d.take().size(), 0u);
  d.loud(31);
  d.quiet();
  d.loud(4);
  CHECK_EQ(d.take().size(), 0u);
  d.feed(31ULL * d.rate, .25, .1, 1024, next);
  d.feed(d.rate / 2, 0, 0, 1024, next);
  d.feed(4ULL * d.rate, .25, .1, 1024, next);
  CHECK_EQ(d.take(INT64_MAX, next).size(), 1u);
}

void cooldown_boundary_is_inclusive() {
  for (int offset : {-1, 0}) {
    Detector d;
    d.warm();
    d.quiet();
    d.loud(3.5);
    CHECK_EQ(d.take().size(), 1u);
    d.feed(119LL * d.rate + offset, .25, .1);
    d.quiet();
    d.loud(4);
    CHECK_EQ(d.take().size(), offset == 0 ? 1u : 0u);
  }
}

void stale_observer_does_not_consume_a_new_scope_notification() {
  Detector d;
  auto current = scope;
  ++current.audio_revision;
  d.feed(31ULL * d.rate, .25, .1, 1024, current);
  d.feed(d.rate / 2, 0, 0, 1024, current);
  d.feed(4ULL * d.rate, .25, .1, 1024, current);
  CHECK_EQ(d.take(INT64_MAX, scope).size(), 0u);
  CHECK_EQ(d.take(INT64_MAX, current).size(), 1u);
}

void shifted_audio_origin_keeps_the_thirty_second_exclusion() {
  constexpr int64_t rate = 48000;
  for (int64_t offset : {-rate * 60, rate * 8 * 3600}) {
    Detector d;
    d.sample = offset;
    d.loud(1);
    d.quiet();
    d.loud(29.5);
    CHECK_EQ(d.take().size(), 0u);
    d.quiet();
    d.loud(4);
    const auto out = d.take();
    CHECK_EQ(out.size(), 1u);
    const auto origin = offset * 1'000'000 / rate;
    CHECK_EQ(out[0].start_us, origin + 31'000'000);
    CHECK_EQ(out[0].decision_us, origin + 34'000'000);
  }
}

void channels_thresholds_and_frame_median() {
  for (int channels : {1, 3}) {
    Detector d;
    d.channels = channels;
    d.warm();
    d.quiet();
    d.loud(4);
    CHECK_EQ(d.take().size(), 0u);
  }
  for (bool qualifies : {false, true}) {
    Detector d;
    d.warm();
    d.quiet();
    d.feed(d.rate / 10, .25, .25, d.rate / 10);
    for (int i = 0; i < 4; ++i) {
      const double db = i < (qualifies ? 2 : 3) ? -40 : -30;
      const double k = std::pow(10.0, db / 20), r = .25 * (1 - k) / (1 + k);
      d.feed(d.rate / 2, .25, r, d.rate / 2);
    }
    d.loud(1);
    CHECK_EQ(d.take().size(), qualifies ? 1u : 0u);
  }
  for (int deepSamples : {959, 960}) {
    Detector d;
    d.warm();
    for (int n = 0; n < 20; ++n) {
      d.feed(deepSamples, 0, 0, 479);
      d.feed(240, .001, .001);
    }
    d.loud(4);
    CHECK_EQ(d.take().size(), deepSamples == 960 ? 1u : 0u);
  }
  Detector d;
  d.warm();
  d.quiet();
  // One-sample decoded frames overflow the finite median storage and fail closed.
  d.feed(3ULL * d.rate, .25, .1, 1);
  CHECK_EQ(d.take().size(), 0u);
}

void formats_layouts_cooldown_and_bounded_queue() {
  for (auto fmt : {KIRINO_SAMPLE_F64, KIRINO_SAMPLE_F32, KIRINO_SAMPLE_S16, KIRINO_SAMPLE_S32,
                   KIRINO_SAMPLE_U8})
    for (bool planar : {false, true}) {
      Detector d;
      d.feed(31ULL * d.rate, .25, .1, 1024, scope, fmt, planar);
      d.feed(d.rate / 2, 0, 0, 1024, scope, fmt, planar);
      d.feed(4ULL * d.rate, .25, .1, 1024, scope, fmt, planar);
      CHECK_EQ(d.take().size(), 1u);
      d.quiet();
      d.loud(4);
      CHECK_EQ(d.take().size(), 0u);
    }
  Detector d;
  d.rate = 200;
  d.warm();
  for (int n = 0; n < 100; ++n) {
    d.quiet(.5, 40);
    d.feed(124ULL * d.rate, .25, .1, 40);
  }
  auto out = d.take();
  CHECK_LE(out.size(), 64u);
  CHECK_EQ(out.size(), 64u);
}
} // namespace

int main() {
  try {
    long_quiet_transition_can_notify_after_mono_programme();
    long_quiet_transition_needs_observed_mono_and_stereo_change();
    fragmented_quiet_does_not_qualify_for_the_long_transition();
    backwards_frame_start_cannot_use_pruned_stereo_history();
    exact_runs_and_playback_deadline();
    rejects_incomplete_short_long_warmup_and_mono_equivalent();
    f70_counts_only_complete_twenty_ms_runs();
    range_scope_toggle_and_gap_discard_pending();
    selection_floor_rejects_old_pcm_and_results();
    cooldown_boundary_is_inclusive();
    stale_observer_does_not_consume_a_new_scope_notification();
    shifted_audio_origin_keeps_the_thirty_second_exclusion();
    channels_thresholds_and_frame_median();
    formats_layouts_cooldown_and_bounded_queue();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
