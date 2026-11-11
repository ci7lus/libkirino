// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kirino::commercial {
inline constexpr int64_t kWindowUs = 5000;
// -55 dBFS, 10^(-55/20).
inline constexpr float kSilentPeak = 0.0017783f;
// 29 whole 5 ms windows: a 150 ms silence covers at least this many at any
// phase against the window grid, and a 140 ms silence never does.
inline constexpr size_t kMinSilentWindows = 29;
inline constexpr int64_t kMaxGapUs = 40000;
inline constexpr int64_t kHistoryUs = 120'000'000;
inline constexpr int64_t kDuplicateUs = 20000;

struct Silence {
  int64_t center_us;
  int64_t duration_us;
  uint64_t range; // Silences of different ranges are not linked.
};

// Turns window peaks into silences. Windows are 5 ms of the loudest channel.
class SilenceMeter {
public:
  // Windows are contiguous from start_us. Returns the silence that ended in
  // them; when several ended, the last. A gap of more than 40 ms before the
  // first window ends the open silence there.
  std::optional<Silence> feed(int64_t start_us, const float *peaks, size_t window_count);
  // A seek: the open silence has no known end and is dropped.
  void begin_range();

  // Start of the quiet run still open after the last window, of any length.
  std::optional<int64_t> open_start_us() const {
    return silent_ ? std::optional<int64_t>(begin_us_) : std::nullopt;
  }

  // End of the quiet run that began at the first window of the range and has
  // closed, of any length. Its true start lies before the range.
  std::optional<int64_t> head_end_us() const { return head_end_us_; }

private:
  std::optional<Silence> close();
  uint64_t range_ = 0;
  bool seen_ = false;
  int64_t end_us_ = 0;   // End of the last window.
  size_t silent_ = 0;    // Windows in the open silence.
  int64_t begin_us_ = 0; // Start of the open silence.
  bool in_head_ = false; // The open silence began at the range's first window.
  std::optional<int64_t> head_end_us_;
};

// Silences within 120 s of the newest one, ordered by center.
class SilenceHistory {
public:
  // A silence within 20 ms of a recorded one is the same silence heard again.
  void add(const Silence &);
  // Newest first, centers in [position_us - window_us, position_us].
  size_t anchors(int64_t position_us, int64_t window_us, int64_t *out, size_t capacity) const;
  std::span<const Silence> in_window(int64_t position_us, int64_t window_us) const;

  size_t size() const { return entries_.size(); }

  void clear() { entries_.clear(); }

private:
  std::vector<Silence> entries_;
};
} // namespace kirino::commercial
