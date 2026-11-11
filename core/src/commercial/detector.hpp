// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "commercial/break_classifier.hpp"
#include "commercial/silence.hpp"
#include "kirino/commercial.h"
#include "timing/timestamp_domain.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace kirino::commercial {
inline constexpr int64_t kAnchorWindowUs = 45'000'000;

namespace detail {
template <class T> float read(const uint8_t *p, float scale, float offset = 0) {
  T v;
  std::memcpy(&v, p, sizeof v);
  return float(std::fabs(double(v) * scale - offset));
}

// Largest absolute sample over [from, to) of every channel, scaled to +-1.
inline float peak(const KirinoFrameView &f, size_t from, size_t to) {
  size_t size = 0;
  switch (f.sample_format) {
  case KIRINO_SAMPLE_F32:
    size = 4;
    break;
  case KIRINO_SAMPLE_S16:
    size = 2;
    break;
  case KIRINO_SAMPLE_S32:
    size = 4;
    break;
  case KIRINO_SAMPLE_F64:
    size = 8;
    break;
  case KIRINO_SAMPLE_U8:
    size = 1;
    break;
  default:
    return 0;
  }
  const size_t channels = size_t(f.channels);
  float peak = 0;
  for (size_t ch = 0; ch < channels; ++ch) {
    const auto &plane = f.planes[f.planar ? ch : 0];
    const size_t step = f.planar ? size : size * channels;
    const size_t base = f.planar ? 0 : ch * size;
    for (size_t n = from; n < to; ++n) {
      const uint8_t *p = plane.data + base + n * step;
      float v = 0;
      switch (f.sample_format) {
      case KIRINO_SAMPLE_F32:
        v = read<float>(p, 1);
        break;
      case KIRINO_SAMPLE_S16:
        v = read<int16_t>(p, 1.0f / 32768);
        break;
      case KIRINO_SAMPLE_S32:
        v = read<int32_t>(p, 1.0f / 2147483648.0f);
        break;
      case KIRINO_SAMPLE_F64:
        v = read<double>(p, 1);
        break;
      default:
        v = read<uint8_t>(p, 1.0f / 128, 1);
        break;
      }
      peak = std::max(peak, v);
    }
  }
  return peak;
}
} // namespace detail

// One mutex guards everything: a worker feeds while the session reads.
class Detector {
public:
  void reset() {
    std::lock_guard lock(mutex_);
    breaks_.reset();
    meter_ = {};
    history_.clear();
    drop_window();
    have_expected_ = false;
  }

  void begin_range() {
    std::lock_guard lock(mutex_);
    breaks_.begin_range();
    meter_.begin_range();
    drop_window();
    have_expected_ = false;
  }

  void configure_notifications(bool enabled, uint64_t generation) {
    std::lock_guard lock(mutex_);
    breaks_.configure(enabled, generation);
  }

  void require_scope(KirinoCommercialScope scope) {
    std::lock_guard lock(mutex_);
    breaks_.require_scope(scope);
  }

  size_t take_breaks(int64_t position, KirinoCommercialScope scope, KirinoCommercialBreak *out,
                     size_t capacity) {
    std::lock_guard lock(mutex_);
    return breaks_.take(position, scope, out, capacity);
  }

  void feed_audio(const KirinoFrameView &f, std::optional<KirinoCommercialScope> scope = {}) {
    std::lock_guard lock(mutex_);
    if (scope && !breaks_.admit(*scope))
      return;
    auto invalid = [&] { breaks_.discontinuity(); };
    if (f.kind != KIRINO_MEDIA_AUDIO || !f.pts.valid || f.pts.timescale <= 0 ||
        f.sample_format == KIRINO_SAMPLE_UNKNOWN || f.sample_rate < 200 || f.channels <= 0 ||
        f.sample_count <= 0 || !f.planes) {
      invalid();
      return;
    }
    int64_t pts_us = 0;
    if (!kirino::time::rescale_to_microseconds(f.pts.value, {1, uint32_t(f.pts.timescale)},
                                               pts_us)) {
      invalid();
      return;
    }
    // Every plane must hold the samples the frame claims.
    size_t width = 0;
    switch (f.sample_format) {
    case KIRINO_SAMPLE_F32:
    case KIRINO_SAMPLE_S32:
      width = 4;
      break;
    case KIRINO_SAMPLE_S16:
      width = 2;
      break;
    case KIRINO_SAMPLE_F64:
      width = 8;
      break;
    case KIRINO_SAMPLE_U8:
      width = 1;
      break;
    default:
      invalid();
      return;
    }
    const size_t channels = size_t(f.channels), count = size_t(f.sample_count);
    const size_t planes = f.planar ? channels : 1;
    if (count > SIZE_MAX / width || (!f.planar && count * width > SIZE_MAX / channels)) {
      invalid();
      return;
    }
    const size_t need = f.planar ? count * width : count * width * channels;
    if (f.plane_count < planes) {
      invalid();
      return;
    }
    for (size_t n = 0; n < planes; ++n)
      if (!f.planes[n].data || f.planes[n].size < need) {
        invalid();
        return;
      }
    breaks_.feed(f, pts_us, width);
    const size_t window = size_t(f.sample_rate / 200);
    if (filled_ && (f.sample_rate != rate_ || !have_expected_ ||
                    std::llabs(pts_us - expected_us_) > kMaxGapUs))
      drop_window();
    rate_ = f.sample_rate;
    for (size_t at = 0; at < count;) {
      const size_t take = std::min(count - at, window - filled_);
      if (!filled_)
        window_start_us_ = pts_us + int64_t(at) * 1'000'000 / f.sample_rate;
      peak_ = std::max(peak_, detail::peak(f, at, at + take));
      filled_ += take;
      at += take;
      if (filled_ == window) {
        if (auto silence = meter_.feed(window_start_us_, &peak_, 1))
          history_.add(*silence);
        drop_window();
      }
    }
    expected_us_ = pts_us + int64_t(count) * 1'000'000 / f.sample_rate;
    have_expected_ = true;
  }

  std::optional<int64_t> open_silence_start() const {
    std::lock_guard lock(mutex_);
    return meter_.open_start_us();
  }

  std::optional<int64_t> head_silence_end() const {
    std::lock_guard lock(mutex_);
    return meter_.head_end_us();
  }

  size_t anchors(int64_t position_us, int64_t *out, size_t capacity) const {
    std::lock_guard lock(mutex_);
    return history_.anchors(position_us, kAnchorWindowUs, out, capacity);
  }

  std::vector<Silence> silences(int64_t position_us, size_t capacity) const {
    std::lock_guard lock(mutex_);
    auto recent = history_.in_window(position_us, kAnchorWindowUs);
    recent = recent.last(std::min(recent.size(), capacity));
    return {recent.begin(), recent.end()};
  }

private:
  void drop_window() {
    filled_ = 0;
    peak_ = 0;
  }

  mutable std::mutex mutex_;
  BreakClassifier breaks_;
  SilenceMeter meter_;
  SilenceHistory history_;
  // The 5 ms window being filled, possibly across frames.
  size_t filled_ = 0;
  float peak_ = 0;
  int64_t window_start_us_ = 0;
  int32_t rate_ = 0;
  int64_t expected_us_ = 0; // Time after the last sample fed.
  bool have_expected_ = false;
};
} // namespace kirino::commercial
