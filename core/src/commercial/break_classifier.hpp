// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/commercial.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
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
    run_ = {};
    candidates_.clear();
    results_.clear();
    cooldown_.reset();
    expected_.reset();
    trusted_ = false;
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
    const double ratio =
        mid > 0 ? 10 * std::log10((side + 1e-12) / mid) : std::numeric_limits<double>::infinity();
    if (energy / (2.0 * f.sample_count) > 1e-5) {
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
    constexpr double deep = 0.00031622776601683794; // 10^(-70/20)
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
        if (run_.samples <= uint64_t(rate_) * 3)
          ++run_.samples;
        if (peak < deep) {
          if (run_.deep <= uint64_t(rate_) * 3)
            ++run_.deep;
        } else
          close_deep();
      } else {
        if (run_.samples) {
          close_deep();
          const double length = double(run_.samples) / rate_;
          if (run_.trusted && run_.start >= *origin_ + 30 - 1e-9 &&
              run_.samples * 10 >= uint64_t(rate_) * 4 && run_.samples <= uint64_t(rate_) * 3 &&
              run_.qualified * 4 >= run_.samples * 3 && candidates_.size() < kMaxCandidates) {
            const double end = run_.start + length;
            candidates_.push_back(
                {run_.start, end, std::max(run_.start + 3, end + 2.1), {}, false});
          }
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
      std::sort(c.ratios.begin(), c.ratios.end());
      const size_t n = c.ratios.size();
      const double median = n % 2 ? c.ratios[n / 2] : (c.ratios[n / 2 - 1] + c.ratios[n / 2]) / 2;
      if (median >= -35) {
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

  void close_deep() {
    if (run_.deep * 50 >= uint64_t(rate_))
      run_.qualified = std::min(run_.qualified + run_.deep, uint64_t(rate_) * 3 + 1);
    run_.deep = 0;
  }

  void begin_range_preserving_results() {
    run_ = {};
    candidates_.clear();
    expected_.reset();
    trusted_ = false;
  }

  struct Run {
    double start = 0;
    uint64_t samples = 0, deep = 0, qualified = 0;
    bool trusted = false;
  } run_;

  struct Candidate {
    double start, end, decision;
    std::vector<double> ratios;
    bool overflow;
  };

  bool enabled_ = false, trusted_ = false, planar_ = false;
  uint64_t generation_ = 0, format_id_ = 0;
  int32_t rate_ = 0;
  KirinoSampleFormat format_ = KIRINO_SAMPLE_UNKNOWN;
  std::optional<KirinoCommercialScope> scope_;
  std::optional<double> origin_, expected_, cooldown_;
  std::deque<Candidate> candidates_;
  std::deque<KirinoCommercialBreak> results_;
};
} // namespace kirino::commercial
