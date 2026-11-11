// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/commercial.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <optional>
#include <vector>

namespace kirino::commercial {
// Called only under Detector's mutex. PCM and decoded-frame statistics have
// different boundaries; neither the 5 ms anchor grid nor output PCM is used.
class BreakClassifier {
public:
  void reset() {
    origin_.reset();
    begin_range();
  }

  void begin_range() {
    begin_range_preserving_results();
    results_.clear();
    cooldown_.reset();
  }

  void configure(bool enabled, uint64_t generation) {
    if (generation_ != generation) {
      generation_ = generation;
      scope_.reset();
      begin_range();
    }
    if (enabled_ != enabled) {
      enabled_ = enabled;
      begin_range();
    }
  }

  bool admit(KirinoCommercialScope s) {
    if (s.generation != generation_)
      return false;
    if (scope_) {
      if (s.native_epoch < scope_->native_epoch || s.audio_revision < scope_->audio_revision)
        return false;
      if (!same(s, *scope_))
        reset();
    }
    scope_ = s;
    return true;
  }

  void require_scope(KirinoCommercialScope s) { (void)admit(s); }

  void discontinuity() { begin_range_preserving_results(); }

  void feed(const KirinoFrameView &f, int64_t pts, size_t width) {
    if (!origin_)
      origin_ = double(pts) / 1e6;
    if (!enabled_)
      return;
    if (f.channels != 2) {
      discontinuity();
      return;
    }
    const double start = double(pts) / 1e6;
    const double duration = double(f.sample_count) / f.sample_rate;
    const double tolerance = 1.5 / f.sample_rate;
    if (expected_ && (f.sample_rate != rate_ || f.sample_format != format_ || f.planar != planar_ ||
                      f.format_id != format_id_ || std::abs(start - *expected_) > tolerance))
      discontinuity();
    rate_ = f.sample_rate;
    format_ = f.sample_format;
    planar_ = f.planar;
    format_id_ = f.format_id;
    // Reject the entire frame on nonfinite PCM, even if its prefix looked silent.
    double energy = 0, side = 0, mid = 0;
    for (int32_t n = 0; n < f.sample_count; ++n) {
      const double l = sample(f, n, 0, width), r = sample(f, n, 1, width);
      if (!std::isfinite(l) || !std::isfinite(r)) {
        discontinuity();
        return;
      }
      energy += l * l + r * r;
      side += (l - r) * (l - r);
      mid += (l + r) * (l + r);
    }
    if (!std::isfinite(energy) || !std::isfinite(side) || !std::isfinite(mid)) {
      discontinuity();
      return;
    }
    if (!expected_)
      history_start_ = start;
    const double ratio =
        mid > 0 ? 10 * std::log10((side + 1e-12) / mid) : std::numeric_limits<double>::infinity();
    if (energy / (2.0 * f.sample_count) > 1e-5) {
      remember_active_frame(start, ratio);
      for (auto &c : candidates_) {
        if (start >= c.end + .1 - 1e-9 && start < c.end + 2.1 - 1e-9) {
          if (c.ratios.size() == kMaxFrameStatistics)
            c.overflow = true;
          else
            c.ratios.push_back(ratio);
        }
      }
    }
    constexpr double quiet = 0.0017782794100389228; // 10^(-55/20)
    constexpr double deep60 = 0.001;
    constexpr double deep70 = 0.00031622776601683794;
    for (int32_t n = 0; n < f.sample_count; ++n) {
      const double peak =
          std::max(std::abs(sample(f, n, 0, width)), std::abs(sample(f, n, 1, width)));
      const double at = start + double(n) / rate_;
      if (peak < quiet) {
        if (!run_.samples) {
          run_.start = at;
          run_.trusted = trusted_;
        }
        // Long silence is rejected, so its counters need not grow without bound.
        if (run_.samples <= uint64_t(rate_) * kMaxSilenceSeconds)
          ++run_.samples;
        track_depth(run_.at60, peak < deep60);
        track_depth(run_.at70, peak < deep70);
      } else {
        if (run_.samples) {
          close_silence();
          run_ = {};
        }
        trusted_ = true;
      }
    }
    expected_ = start + duration;
    while (!candidates_.empty() && candidates_.front().decision <= *expected_ + 1e-9) {
      auto c = std::move(candidates_.front());
      candidates_.pop_front();
      if (c.overflow || c.ratios.empty() || (cooldown_ && c.start < *cooldown_ - 1e-9))
        continue;
      const double post = median(c.ratios);
      if (post >= -35 && (!c.pre_ratio || post - *c.pre_ratio >= 15)) {
        cooldown_ = c.decision + 120;
        if (results_.size() < kMaxResults)
          results_.push_back({int64_t(std::llround(c.start * 1e6)),
                              int64_t(std::llround(c.decision * 1e6)),
                              scope_.value_or(KirinoCommercialScope{generation_, 0, 0})});
      }
    }
  }

  size_t take(int64_t position, KirinoCommercialScope scope, KirinoCommercialBreak *out,
              size_t capacity) {
    size_t n = 0;
    while (!results_.empty()) {
      const auto &r = results_.front();
      if (!same(r.scope, scope) || r.decision_us > position || n == capacity)
        break;
      out[n++] = r;
      results_.pop_front();
    }
    return n;
  }

private:
  static constexpr size_t kMaxCandidates = 8, kMaxFrameStatistics = 8192, kMaxResults = 64;
  static constexpr int kPreSeconds = 15, kMaxSilenceSeconds = 3;

  struct Depth {
    uint64_t samples = 0, qualified = 0;
  };

  struct FrameRatio {
    double start, ratio;
  };

  static bool same(KirinoCommercialScope a, KirinoCommercialScope b) {
    return a.generation == b.generation && a.native_epoch == b.native_epoch &&
           a.audio_revision == b.audio_revision;
  }

  template <class T> static double read(const uint8_t *p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return double(v);
  }

  static double sample(const KirinoFrameView &f, int32_t n, int ch, size_t width) {
    const auto *p =
        f.planes[f.planar ? ch : 0].data + (f.planar ? size_t(n) : size_t(n) * 2 + ch) * width;
    switch (f.sample_format) {
    case KIRINO_SAMPLE_F32:
      return read<float>(p);
    case KIRINO_SAMPLE_F64:
      return read<double>(p);
    case KIRINO_SAMPLE_S16:
      return read<int16_t>(p) / 32768;
    case KIRINO_SAMPLE_S32:
      return read<int32_t>(p) / 2147483648.0;
    default:
      return (read<uint8_t>(p) - 128) / 128;
    }
  }

  static double median(std::vector<double> &values) {
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
  }

  void remember_active_frame(double start, double ratio) {
    const double earliest = run_.samples ? std::min(run_.start, start) : start;
    const double first_needed = earliest - kPreSeconds;
    while (!history_.empty() && (history_.front().start < first_needed - 1e-9 ||
                                 history_.size() == kMaxFrameStatistics)) {
      const double discarded = history_.front().start;
      history_discarded_ = std::max(history_discarded_.value_or(discarded), discarded);
      history_.pop_front();
    }
    history_.push_back({start, ratio});
  }

  std::optional<double> pre_silence_median(double start) const {
    const double first = start - kPreSeconds, last = start - .1;
    if (first < history_start_ - 1e-9 ||
        (history_discarded_ && *history_discarded_ >= first - 1e-9))
      return std::nullopt;
    std::vector<double> ratios;
    for (const auto &frame : history_) {
      if (frame.start >= first - 1e-9 && frame.start < last - 1e-9)
        ratios.push_back(frame.ratio);
    }
    if (ratios.empty())
      return std::nullopt;
    return median(ratios);
  }

  void close_depth(Depth &depth) {
    if (depth.samples * 50 >= uint64_t(rate_))
      depth.qualified =
          std::min(depth.qualified + depth.samples, uint64_t(rate_) * kMaxSilenceSeconds + 1);
    depth.samples = 0;
  }

  void track_depth(Depth &depth, bool below_threshold) {
    if (!below_threshold)
      close_depth(depth);
    else if (depth.samples <= uint64_t(rate_) * kMaxSilenceSeconds)
      ++depth.samples;
  }

  void close_silence() {
    close_depth(run_.at60);
    close_depth(run_.at70);
    if (!run_.trusted || run_.start < *origin_ + 30 - 1e-9 ||
        run_.samples * 10 < uint64_t(rate_) * 4 ||
        run_.samples > uint64_t(rate_) * kMaxSilenceSeconds)
      return;
    std::optional<double> pre_ratio;
    if (run_.at70.qualified * 4 < run_.samples * 3) {
      if (run_.samples * 5 < uint64_t(rate_) * 4 || run_.at60.qualified * 5 < run_.samples * 4)
        return;
      pre_ratio = pre_silence_median(run_.start);
      if (!pre_ratio || *pre_ratio >= -45)
        return;
    }
    if (candidates_.size() == kMaxCandidates) {
      if (pre_ratio)
        return;
      const auto newest_fallback =
          std::find_if(candidates_.rbegin(), candidates_.rend(),
                       [](const auto &c) { return c.pre_ratio.has_value(); });
      if (newest_fallback == candidates_.rend())
        return;
      candidates_.erase(std::prev(newest_fallback.base()));
    }
    const double end = run_.start + double(run_.samples) / rate_;
    candidates_.push_back(
        {run_.start, end, std::max(run_.start + 3, end + 2.1), pre_ratio, {}, false});
  }

  void begin_range_preserving_results() {
    run_ = {};
    candidates_.clear();
    expected_.reset();
    trusted_ = false;
    history_.clear();
    history_discarded_.reset();
  }

  struct Run {
    double start = 0;
    uint64_t samples = 0;
    Depth at60, at70;
    bool trusted = false;
  } run_;

  struct Candidate {
    double start, end, decision;
    std::optional<double> pre_ratio;
    std::vector<double> ratios;
    bool overflow;
  };

  bool enabled_ = false, trusted_ = false, planar_ = false;
  uint64_t generation_ = 0, format_id_ = 0;
  int32_t rate_ = 0;
  KirinoSampleFormat format_ = KIRINO_SAMPLE_UNKNOWN;
  std::optional<KirinoCommercialScope> scope_;
  std::optional<double> origin_, expected_, cooldown_, history_discarded_;
  double history_start_ = 0;
  std::deque<FrameRatio> history_;
  std::deque<Candidate> candidates_;
  std::deque<KirinoCommercialBreak> results_;
};
} // namespace kirino::commercial
