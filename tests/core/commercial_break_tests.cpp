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

void short_silence_needs_ten_active_seconds_before_it() {
  for (size_t shortfall : {1u, 0u}) {
    Detector d;
    d.rate = 1000;
    d.loud(15);
    // This frame starts a second before the history window.
    d.feed(11000 - shortfall, .25, .1, 11000);
    d.feed(5000 + shortfall, .002, .002);
    d.quiet(.999);
    d.loud(3);
    CHECK_EQ(d.take().size(), shortfall == 0 ? 1u : 0u);
  }
  Detector d;
  d.rate = 200;
  d.feed(21 * size_t(d.rate), .002, .002);
  d.loud(10); // The last 100 ms are outside the window.
  d.quiet();
  d.feed(600, .25, .1, 100);
  CHECK_EQ(d.take().size(), 0u);
}

void short_silence_rejects_six_pauses_in_the_pre_window() {
  for (bool leading : {false, true}) {
    for (size_t edge : {299u, 300u}) {
      Detector d;
      d.rate = 1000;
      // The history window spans [16.0, 30.9). Only part of the sixth pause counts.
      d.feed(leading ? 15900 : 20000 - edge, .25, .1);
      if (leading)
        d.feed(edge, .002, .002, 50);
      for (int i = 0; i < 5; ++i) {
        d.loud(1);
        d.feed(200, .002, .002, 50);
        d.loud(1);
      }
      if (leading)
        d.feed(4100 - edge, .25, .1);
      else
        d.feed(edge, .002, .002, 50);
      d.quiet(.999);
      d.loud(3);
      CHECK_EQ(d.take().size(), edge == 300 ? 0u : 1u);
    }
  }
}

void repeated_pauses_need_full_history_and_a_brief_deep_silence() {
  for (int scenario = 0; scenario < 3; ++scenario) {
    Detector d;
    d.rate = 1000;
    d.loud(31, .25);
    if (scenario == 0)
      d.sample += d.rate; // The new range contains fewer than 15 seconds.
    for (int i = 0; i < 6; ++i) {
      d.feed(200, .002, .002);
      d.loud(1, .25);
    }
    if (scenario == 2)
      d.feed(800, .0008, .0008);
    else
      d.quiet(scenario == 0 ? .5 : 1);
    d.loud(3);
    CHECK_EQ(d.take().size(), 1u);
  }
}

void short_silence_needs_a_continuous_second_in_the_post_window() {
  for (bool leading : {false, true}) {
    for (size_t shortfall : {0u, 1u}) {
      Detector d;
      d.warm();
      d.quiet();
      // Each side crosses a window edge. In total about 1.8 seconds are active.
      d.feed(leading ? 52800 - shortfall : 43200, .25, .1);
      d.feed(9600 + shortfall, .002, .002);
      d.feed(76800, .25, .1);
      CHECK_EQ(d.take().size(), shortfall ? 0u : 1u);
    }
  }
}

void short_silence_counts_only_audio_inside_the_post_window() {
  for (size_t shortfall : {1u, 0u}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    d.quiet();
    // The first active frame closes the silence and crosses the 100 ms edge.
    d.feed(1600 - shortfall, .25, .1, 800);
    d.feed(1400 + shortfall, .002, .002);
    CHECK_EQ(d.take().size(), shortfall == 0 ? 1u : 0u);
  }
  Detector d;
  d.rate = 200;
  d.warm();
  d.quiet();
  d.feed(140, .002, .002);
  d.feed(500, .25, .1, 500); // Only 1.4 seconds fall inside the window.
  CHECK_EQ(d.take().size(), 0u);
}

void rounded_frame_timestamps_keep_exact_active_durations() {
  for (size_t shortfall : {1u, 0u}) {
    Detector pre;
    pre.feed(26 * size_t(pre.rate), .25, .1, 479);
    pre.feed(5 * size_t(pre.rate) + shortfall, .002, .002);
    pre.quiet();
    pre.loud(3);
    CHECK_EQ(pre.take().size(), shortfall == 0 ? 1u : 0u);

    Detector post;
    post.warm();
    post.quiet();
    post.feed(8 * size_t(post.rate) / 5 - shortfall, .25, .1);
    post.feed(2 * size_t(post.rate), .002, .002);
    CHECK_EQ(post.take().size(), shortfall == 0 ? 1u : 0u);
  }
}

void missing_history_is_not_evidence_of_inactivity() {
  for (bool enough_after : {false, true}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    kirino_commercial_detector_begin_range(d.raw);
    d.loud(1);
    d.quiet();
    d.feed(enough_after ? 2000 : 1000, .25, .1, 100);
    d.feed(2000, .002, .002);
    CHECK_EQ(d.take().size(), enough_after ? 1u : 0u);
  }
  Detector d;
  d.rate = 1000;
  d.feed(31000, .25, .1, 1); // Active history exceeds the frame budget.
  d.quiet();
  d.loud(3);
  CHECK_EQ(d.take().size(), 1u);
}

void quiet_stereo_noise_is_not_a_spot() {
  for (size_t loud : {0, 99, 100}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    d.quiet(1);
    d.feed(100, .25, .1);
    d.feed(loud, .25, .1);
    d.feed(2000 - loud, .008, .004, 100);
    CHECK_EQ(d.take().size(), loud >= 100 ? 1u : 0u);
  }
}

void a_long_fade_uses_the_quiet_audio_on_both_sides() {
  struct Case {
    size_t before, after;
    bool expected;
  };

  for (auto c : {Case{450, 50, true}, Case{451, 50, false}, Case{490, 19, true},
                 Case{490, 20, false}, Case{0, 600, true}, Case{600, 0, true}}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    // Above the -55 dBFS peak threshold, below the -50 dBFS active threshold.
    d.feed(c.before, .002, .002, 10);
    d.quiet(2.5);
    d.feed(c.after, .002, .002, 10);
    d.loud(3);
    CHECK_EQ(d.take().size(), c.expected ? 1u : 0u);
  }
}

void a_centered_intro_needs_a_second_pause_and_distinct_channels() {
  struct Case {
    size_t distinct, loud, pause;
    double before;
    bool expected;
  };

  for (auto c : {Case{250, 1250, 200, .1, true}, Case{249, 1250, 200, .1, false},
                 Case{0, 1250, 200, .1, false}, Case{250, 1249, 200, .1, false},
                 Case{250, 1250, 199, .1, false}, Case{250, 1250, 200, .25, false}}) {
    Detector d;
    d.rate = 1000;
    d.loud(31, c.before);
    d.quiet(1);
    d.feed(100, .25, .25);
    d.feed(c.distinct, .25, .2498, 25);
    d.feed(c.loud - c.distinct, .25, .25, 25);
    d.feed(2000 - c.loud - c.pause, .01, .01, 25);
    d.feed(c.pause, 0, 0, 25);
    CHECK(d.take(34'099'999).empty());
    CHECK_EQ(d.take(34'100'000).size(), c.expected ? 1u : 0u);
  }
}

void the_first_stereo_spot_after_an_intro_preserves_its_cooldown() {
  for (bool confirmed : {true, false}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    d.quiet(1);
    d.feed(400, .25, .2498, 25);
    d.feed(1400, .25, .25, 25);
    d.quiet(.5);
    CHECK_EQ(d.take().size(), 1u);
    d.loud(1, .25);
    d.quiet(.5);
    d.loud(120.2, confirmed ? .1 : .25);
    d.quiet(1);
    d.loud(3);
    CHECK_EQ(d.take().size(), confirmed ? 0u : 1u);
  }
}

void a_narrow_stereo_mix_needs_a_level_and_width_change() {
  const auto right = [](double db) {
    const double ratio = std::pow(10.0, db / 20);
    return (1 - ratio) / (1 + ratio);
  };

  struct Case {
    double before, after, silence;
    size_t loud;
    bool expected;
  };

  for (auto c : {Case{-10, -50, 1, 1500, true}, Case{-10, -50, 1, 1499, false},
                 Case{-10, -50, .999, 1500, false}, Case{-10, -50, 1.251, 1500, false},
                 Case{-40, -50, 1, 2000, false}, Case{-55, -75, 1, 2000, false},
                 Case{-10, -110, 1, 2000, false}, Case{-40, -60, 1.25, 2000, true}}) {
    Detector d;
    d.rate = 1000;
    d.loud(31, .25 * right(c.before));
    d.quiet(c.silence);
    d.feed(100, .25, .25);
    d.feed(c.loud, .25, .25 * right(c.after), 100);
    d.feed(2000 - c.loud, .008, .008 * right(c.after), 100);
    CHECK_EQ(d.take().size(), c.expected ? 1u : 0u);
  }
}

void longer_silences_and_mono_transitions_keep_their_own_evidence() {
  for (bool transition : {false, true}) {
    Detector d;
    d.rate = 1000;
    d.loud(25, .25);
    d.feed(6000, .002, .002);
    if (transition)
      d.feed(900, .0008, .0008);
    else
      d.quiet(1);
    d.feed(1000, .25, .1, 100);
    d.feed(2000, .002, .002);
    CHECK_EQ(d.take().size(), 1u);
  }
}

void sustained_silence_allows_quiet_edges_but_not_fragmented_depth() {
  struct Case {
    size_t deep, edge;
    bool split, expected;
  };

  for (auto c : {Case{1000, 500, false, true}, Case{999, 499, false, false},
                 Case{1000, 501, false, false}, Case{1000, 499, true, false}}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    d.feed(c.edge / 2, .0012, .0012);
    d.feed(c.deep / 2, 0, 0);
    if (c.split)
      d.feed(1, .0012, .0012);
    d.feed(c.deep - c.deep / 2, 0, 0);
    d.feed(c.edge - c.edge / 2, .0012, .0012);
    d.loud(3);
    CHECK_EQ(d.take().size(), c.expected ? 1u : 0u);
  }
}

void short_stereo_passage_requires_sustained_silence_and_a_quarter_second() {
  struct Case {
    double quiet_seconds;
    size_t stereo;
    double right;
    bool expected;
  };

  for (auto c : {Case{1, 250, .1, true}, Case{1, 249, .1, false}, Case{.999, 250, .1, false},
                 Case{1, 250, .23, false}, Case{1, 0, .25, false}}) {
    Detector d;
    d.rate = 1000;
    d.warm();
    d.quiet(c.quiet_seconds);
    d.feed(100, .25, .1);
    d.feed(c.stereo, .25, c.right, 50);
    d.feed(2000 - c.stereo, .25, .25, 50);
    CHECK_EQ(d.take(34'099'999).size(), 0u);
    const auto out = d.take();
    CHECK_EQ(out.size(), c.expected ? 1u : 0u);
    if (!out.empty())
      CHECK_EQ(out.front().start_us, 31'000'000);
  }
  Detector d;
  d.rate = 1000;
  d.warm();
  d.quiet(1);
  d.feed(1900, .25, .25, 50);
  d.feed(300, .25, .1, 300);
  CHECK_EQ(d.take().size(), 0u); // Only 200 ms before the decision.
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

void mark_at(Detector &d, int second) {
  const auto until = int64_t(second) * d.rate;
  CHECK_LE(d.sample, until);
  d.feed(size_t(until - d.sample), .25, .1);
  d.quiet();
  d.loud(3);
}

void periodic_silences_suppress_repeats_until_the_sequence_ends() {
  Detector d;
  d.rate = 1000;
  for (int at : {31, 61, 91, 121, 151, 166, 171, 183})
    mark_at(d, at);
  const auto results = d.take();
  CHECK_EQ(results.size(), 2u);
  CHECK_EQ(results[0].start_us, 31'000'000);
  CHECK_EQ(results[1].start_us, 183'000'000);

  Detector capped;
  capped.rate = 1000;
  for (int at = 31; at <= 271; at += 15)
    mark_at(capped, at);
  const auto bounded = capped.take();
  CHECK_EQ(bounded.size(), 2u);
  CHECK_EQ(bounded[1].start_us, 271'000'000);
}

void periodic_silence_tolerance_includes_both_edges() {
  for (int seconds : {15, 60})
    for (int offset : {-801, -800, 800, 801}) {
      Detector d;
      d.rate = 1000;
      // Only the last pair matches the grid. The next mark is past the cooldown.
      for (int at : {31, 71, 111, 141})
        mark_at(d, at);
      d.feed(size_t((141 + seconds) * d.rate + offset - d.sample), .25, .1);
      d.quiet();
      d.loud(3);
      CHECK_EQ(d.take().size(), std::abs(offset) == 800 ? 1u : 2u);
    }
}

void a_single_grid_match_or_a_gap_does_not_extend_the_cooldown() {
  for (int scenario = 0; scenario < 3; ++scenario) {
    Detector d;
    d.rate = 1000;
    mark_at(d, 31);
    if (scenario == 0) {
      mark_at(d, 71);
      mark_at(d, 106);
    } else if (scenario == 1) {
      mark_at(d, 121); // No intervening boundary for 90 s.
    } else {
      for (int at : {61, 91, 121, 151})
        mark_at(d, at);
      d.sample += d.rate;
    }
    mark_at(d, 166);
    const auto results = d.take();
    CHECK_EQ(results.size(), 2u);
    CHECK_EQ(results[1].start_us, 166'000'000);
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
    short_silence_needs_ten_active_seconds_before_it();
    short_silence_rejects_six_pauses_in_the_pre_window();
    repeated_pauses_need_full_history_and_a_brief_deep_silence();
    short_silence_needs_a_continuous_second_in_the_post_window();
    short_silence_counts_only_audio_inside_the_post_window();
    rounded_frame_timestamps_keep_exact_active_durations();
    missing_history_is_not_evidence_of_inactivity();
    longer_silences_and_mono_transitions_keep_their_own_evidence();
    quiet_stereo_noise_is_not_a_spot();
    a_long_fade_uses_the_quiet_audio_on_both_sides();
    a_centered_intro_needs_a_second_pause_and_distinct_channels();
    the_first_stereo_spot_after_an_intro_preserves_its_cooldown();
    a_narrow_stereo_mix_needs_a_level_and_width_change();
    sustained_silence_allows_quiet_edges_but_not_fragmented_depth();
    short_stereo_passage_requires_sustained_silence_and_a_quarter_second();
    range_scope_toggle_and_gap_discard_pending();
    selection_floor_rejects_old_pcm_and_results();
    cooldown_boundary_is_inclusive();
    periodic_silences_suppress_repeats_until_the_sequence_ends();
    periodic_silence_tolerance_includes_both_edges();
    a_single_grid_match_or_a_gap_does_not_extend_the_cooldown();
    stale_observer_does_not_consume_a_new_scope_notification();
    shifted_audio_origin_keeps_the_thirty_second_exclusion();
    channels_thresholds_and_frame_median();
    formats_layouts_cooldown_and_bounded_queue();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
