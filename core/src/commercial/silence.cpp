// SPDX-License-Identifier: MPL-2.0
#include "commercial/silence.hpp"
#include <algorithm>
#include <cstdlib>

namespace kirino::commercial {
std::optional<Silence> SilenceMeter::close() {
  if (silent_ && in_head_)
    head_end_us_ = end_us_;
  in_head_ = false;
  std::optional<Silence> out;
  if (silent_ >= kMinSilentWindows) {
    auto duration = int64_t(silent_) * kWindowUs;
    out = Silence{begin_us_ + duration / 2, duration, range_};
  }
  silent_ = 0;
  return out;
}

std::optional<Silence> SilenceMeter::feed(int64_t start_us, const float *peaks,
                                          size_t window_count) {
  std::optional<Silence> out;
  if (!window_count)
    return out;
  if (seen_ && std::llabs(start_us - end_us_) > kMaxGapUs) {
    if (auto closed = close())
      out = closed;
  }
  const bool first_feed = !seen_;
  seen_ = true;
  for (size_t n = 0; n < window_count; ++n) {
    auto start = start_us + int64_t(n) * kWindowUs;
    if (peaks[n] <= kSilentPeak) {
      if (!silent_) {
        begin_us_ = start;
        in_head_ = first_feed && n == 0;
      }
      ++silent_;
    } else if (auto closed = close()) {
      out = closed;
    }
    end_us_ = start + kWindowUs;
  }
  return out;
}

void SilenceMeter::begin_range() {
  silent_ = 0;
  seen_ = false;
  in_head_ = false;
  head_end_us_.reset();
  ++range_;
}

void SilenceHistory::add(const Silence &s) {
  auto at = std::lower_bound(entries_.begin(), entries_.end(), s.center_us,
                             [](const Silence &e, int64_t c) { return e.center_us < c; });
  if (at != entries_.end() && at->center_us - s.center_us <= kDuplicateUs)
    return;
  if (at != entries_.begin() && s.center_us - (at - 1)->center_us <= kDuplicateUs)
    return;
  entries_.insert(at, s);
  std::erase_if(entries_, [&](const Silence &e) {
    return std::llabs(e.center_us - s.center_us) > kHistoryUs;
  });
}

size_t SilenceHistory::anchors(int64_t position_us, int64_t window_us, int64_t *out,
                               size_t capacity) const {
  size_t count = 0;
  auto end = std::upper_bound(entries_.begin(), entries_.end(), position_us,
                              [](int64_t p, const Silence &e) { return p < e.center_us; });
  for (auto it = end; it != entries_.begin() && count < capacity;) {
    --it;
    if (it->center_us < position_us - window_us)
      break;
    out[count++] = it->center_us;
  }
  return count;
}
} // namespace kirino::commercial
