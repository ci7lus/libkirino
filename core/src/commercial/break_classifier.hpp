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
    const double mean_square = energy / (2.0 * f.sample_count);
    const bool active = mean_square > 1e-5;
    if (active)
      remember_active_frame(start, duration, ratio);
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
    // A large frame can close the silence and overlap the post window.
    if (active) {
      constexpr double level35 = 0.00031622776601683794; // -35 dBFS
      for (auto &c : candidates_) {
        const double first = c.end + .1, last = c.end + 2.1;
        const double seconds = overlap(start, duration, first, last);
        if (c.stereo_before && seconds > 0) {
          c.trailing_quiet = 0;
          // The ratio used for the median has a noise floor. Require actual
          // side energy to distinguish a centered mix from identical channels.
          if (side > 0 && side >= mid * 1e-9)
            c.distinct_seconds += seconds;
        }
        if (c.brief) {
          c.active_seconds += seconds;
          c.active_run += seconds;
          c.longest_active = std::max(c.longest_active, c.active_run);
        }
        if (mean_square >= level35)
          c.loud_seconds += seconds;
        if (start >= first - 1e-9 && start < last - 1e-9) {
          if (c.ratios.size() == kMaxFrameStatistics)
            c.overflow = true;
          else {
            c.ratios.push_back(ratio);
            if (ratio >= -25)
              c.stereo_seconds += std::min(duration, last - start);
          }
        }
      }
    } else {
      for (auto &c : candidates_) {
        c.active_run = 0;
        if (c.stereo_before)
          c.trailing_quiet += overlap(start, duration, c.end + .1, c.end + 2.1);
      }
    }
    expected_ = start + duration;
    while (!candidates_.empty() && candidates_.front().decision <= *expected_ + 1e-9) {
      auto c = std::move(candidates_.front());
      candidates_.pop_front();
      if (c.overflow || c.ratios.empty() || long_fade(c.start, c.end))
        continue;
      if (!c.mono_before)
        track_periodic_silence(c.start);
      if (cooldown_ && c.start < *cooldown_ - 1e-9) {
        // Preserve the first stereo spot's cooldown if an announcement
        // triggered the notification up to five seconds earlier.
        if (sequence_ && sequence_->intro_until && c.start <= *sequence_->intro_until + 1e-9 &&
            !c.mono_before && c.classify() == Match::spot) {
          cooldown_ = c.decision + 120;
          sequence_->intro_until.reset();
        }
        continue;
      }
      if (sequence_ && c.start < sequence_->suppress_until - 1e-9)
        continue;
      const auto match = c.classify();
      if (match != Match::none) {
        cooldown_ = c.decision + 120;
        sequence_ = Sequence{c.start, c.start + 240, c.start, false, std::nullopt};
        if (match == Match::intro)
          sequence_->intro_until = c.start + 5;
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
  // Frame PTS and the window origin are independently rounded to microseconds.
  static constexpr double kOverlapTolerance = 1e-6 + 1e-9;

  struct Depth {
    uint64_t samples = 0, qualified = 0, longest = 0;
  };

  struct Sequence {
    double previous, limit, suppress_until;
    bool aligned;
    std::optional<double> intro_until;
  };

  struct FrameRatio {
    double start, duration, ratio;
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

  static double overlap(double start, double duration, double first, double last) {
    return std::max(0., std::min(duration, last - start) - std::max(0., first - start));
  }

  void remember_active_frame(double start, double duration, double ratio) {
    const double earliest = run_.samples ? std::min(run_.start, start) : start;
    const double first_needed = earliest - kPreSeconds;
    while (!history_.empty() &&
           (history_.front().start + history_.front().duration < first_needed - 1e-9 ||
            history_.size() == kMaxFrameStatistics)) {
      const double discarded = history_.front().start + history_.front().duration;
      history_discarded_ = std::max(history_discarded_.value_or(discarded), discarded);
      history_.pop_front();
    }
    history_.push_back({start, duration, ratio});
  }

  bool observed_since(double first) const {
    return first >= history_start_ - 1e-9 &&
           (!history_discarded_ || *history_discarded_ <= first + 1e-9);
  }

  // A slowly fading programme can stay below the active-frame level
  // longer than the peak-based silence. Count both quiet edges only when
  // neither side has an abrupt cut and the complete gap was observed.
  bool long_fade(double start, double end) const {
    if (end - start < 2 - kOverlapTolerance)
      return false;
    const auto after =
        std::lower_bound(history_.begin(), history_.end(), end,
                         [](const FrameRatio &frame, double time) { return frame.start < time; });
    if (after == history_.begin() || after == history_.end())
      return false;
    const auto &before = *std::prev(after);
    const double last = before.start + before.duration;
    return start - last >= .02 - kOverlapTolerance &&
           after->start - end >= .02 - kOverlapTolerance &&
           after->start - last > kMaxSilenceSeconds + kOverlapTolerance;
  }

  bool sparse_before(double start) const {
    const double first = start - kPreSeconds, last = start - .1;
    // A seek or a full history buffer leaves the missing audio unknown.
    if (!observed_since(first))
      return false;
    // Dialogue can have enough total sound but many pauses like the candidate.
    double active = 0, previous_end = first;
    int pauses = 0;
    for (const auto &frame : history_) {
      const double seconds = overlap(frame.start, frame.duration, first, last);
      if (seconds <= 0)
        continue;
      if (frame.start - previous_end >= .2 - kOverlapTolerance)
        ++pauses;
      previous_end = std::max(previous_end, frame.start + frame.duration);
      active += seconds;
    }
    if (last - previous_end >= .2 - kOverlapTolerance)
      ++pauses;
    return active < 10 - kOverlapTolerance || pauses >= 6;
  }

  std::optional<double> pre_silence_median(double start) const {
    const double first = start - kPreSeconds, last = start - .1;
    if (!observed_since(first))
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
    depth.longest = std::max(depth.longest, depth.samples);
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

  // Track the grid during the cooldown. Only two consecutive matches can
  // suppress a repeated notification beyond the initial 120 seconds.
  void track_periodic_silence(double start) {
    if (!sequence_)
      return;
    constexpr double step = 15, tolerance = .8, match_limit = tolerance + 1e-9;
    const double gap = start - sequence_->previous;
    if (gap <= 0 || gap > 4 * step + match_limit || start >= sequence_->limit - 1e-9) {
      sequence_.reset();
      return;
    }
    const bool aligned =
        gap >= step - match_limit && std::abs(gap - step * std::round(gap / step)) <= match_limit;
    if (aligned && sequence_->aligned)
      sequence_->suppress_until = std::min(sequence_->limit, start + step + tolerance);
    sequence_->previous = start;
    sequence_->aligned = aligned;
  }

  void close_silence() {
    close_depth(run_.at60);
    close_depth(run_.at70);
    if (!run_.trusted || run_.start < *origin_ + 30 - 1e-9 ||
        run_.samples * 10 < uint64_t(rate_) * 4 ||
        run_.samples > uint64_t(rate_) * kMaxSilenceSeconds)
      return;
    // A fade can lengthen the quiet edges around a continuous second of silence.
    const bool sustained =
        run_.at70.longest >= uint64_t(rate_) && run_.at70.qualified * 3 >= run_.samples * 2;
    std::optional<double> mono_before, stereo_before;
    if (!sustained && run_.at70.qualified * 4 < run_.samples * 3) {
      if (run_.samples * 5 < uint64_t(rate_) * 4 || run_.at60.qualified * 5 < run_.samples * 4)
        return;
      mono_before = pre_silence_median(run_.start);
      if (!mono_before || *mono_before >= -45)
        return;
    } else if (sustained && run_.samples * 4 <= uint64_t(rate_) * 5) {
      stereo_before = pre_silence_median(run_.start);
    }
    if (candidates_.size() == kMaxCandidates) {
      if (mono_before)
        return;
      const auto newest_fallback =
          std::find_if(candidates_.rbegin(), candidates_.rend(),
                       [](const auto &c) { return c.mono_before.has_value(); });
      if (newest_fallback == candidates_.rend())
        return;
      candidates_.erase(std::prev(newest_fallback.base()));
    }
    const double end = run_.start + double(run_.samples) / rate_;
    const bool brief = !mono_before && run_.samples < uint64_t(rate_);
    candidates_.push_back({run_.start, end, std::max(run_.start + 3, end + 2.1), mono_before,
                           stereo_before, sustained, brief, brief && sparse_before(run_.start)});
  }

  void begin_range_preserving_results() {
    run_ = {};
    candidates_.clear();
    expected_.reset();
    sequence_.reset();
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

  enum class Match { none, spot, intro };

  struct Candidate {
    double start, end, decision;
    std::optional<double> mono_before, stereo_before;
    bool sustained, brief, sparse_before;
    double stereo_seconds = 0, active_seconds = 0, loud_seconds = 0;
    double active_run = 0, longest_active = 0;
    std::vector<double> ratios{};
    bool overflow = false;
    double distinct_seconds = 0, trailing_quiet = 0;

    Match classify() {
      // Quiet background noise can have a large side/mid ratio.
      if (loud_seconds < .1 - kOverlapTolerance)
        return Match::none;
      // After a brief pause, require a sustained passage as well as total sound.
      if (brief && (sparse_before || active_seconds < 1.5 - kOverlapTolerance ||
                    longest_active < 1 - kOverlapTolerance))
        return Match::none;
      const double post = median(ratios);
      if (mono_before)
        return post >= -35 && post - *mono_before >= 15 ? Match::spot : Match::none;
      // A spot can start with a centered voice before the stereo bed comes in.
      if (post >= -35 || (sustained && stereo_seconds >= .25 - 1e-9))
        return Match::spot;
      // A centered announcement bounded by two pauses can precede a
      // stereo spot. The second pause must reach the end of the post window.
      if (stereo_before && *stereo_before >= -35 && post < -90 &&
          loud_seconds >= 1.25 - kOverlapTolerance && distinct_seconds >= .25 - kOverlapTolerance &&
          trailing_quiet >= .2 - kOverlapTolerance)
        return Match::intro;
      if (stereo_before && *stereo_before >= -45 && post >= -90 && *stereo_before - post >= 15 &&
          loud_seconds >= 1.5 - kOverlapTolerance)
        return Match::spot;
      return Match::none;
    }
  };

  bool enabled_ = false, trusted_ = false, planar_ = false;
  uint64_t generation_ = 0, format_id_ = 0;
  int32_t rate_ = 0;
  KirinoSampleFormat format_ = KIRINO_SAMPLE_UNKNOWN;
  std::optional<KirinoCommercialScope> scope_;
  std::optional<Sequence> sequence_;
  std::optional<double> origin_, expected_, cooldown_, history_discarded_;
  double history_start_ = 0;
  std::deque<FrameRatio> history_;
  std::deque<Candidate> candidates_;
  std::deque<KirinoCommercialBreak> results_;
};
} // namespace kirino::commercial
