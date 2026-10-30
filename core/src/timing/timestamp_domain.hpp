// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <optional>

namespace kirino::time {

/// Seconds represented by one media timestamp tick.
struct TimeBase {
  std::uint32_t numerator = 0;
  std::uint32_t denominator = 0;
};

struct TimestampConfig {
  TimeBase time_base{};
  /// Timestamp modulus, for example 33 for MPEG-TS PTS/DTS.
  /// Already extended or signed timestamps are retained unchanged.
  std::optional<std::uint8_t> wrap_bits;
};

struct TimestampInput {
  std::optional<std::int64_t> pts_ticks;
  std::optional<std::int64_t> dts_ticks;
  std::optional<std::int64_t> duration_ticks;
  bool discontinuity = false;
};

struct TimestampOutput {
  std::optional<std::int64_t> pts_ticks, dts_ticks, duration_ticks;
  std::optional<std::int64_t> pts_us;
  std::optional<std::int64_t> dts_us;
  std::optional<std::int64_t> duration_us;
};

/// Rescales signed native ticks to microseconds with checked overflow.
///
/// Rounding is nearest integer with ties away from zero.  The output is
/// unchanged when the timebase is invalid or the result does not fit in an
/// int64_t.  This helper is shared by the portable C ABI and the normalizer so
/// all consumers use the same cross-platform checked arithmetic.
[[nodiscard]] bool rescale_to_microseconds(std::int64_t ticks, TimeBase base,
                                           std::int64_t &microseconds) noexcept;

[[nodiscard]] bool compare_fractions(std::uint64_t left_numerator, std::uint64_t left_denominator,
                                     std::uint64_t right_numerator, std::uint64_t right_denominator,
                                     int &order) noexcept;

enum class NormalizeStatus : std::int32_t { ok = 0, invalid_argument = 1, overflow = 2 };

/// Converts and unwraps one timestamp clock domain.
///
/// One instance is single-threaded and belongs to one clock domain. Keep its
/// timebase and wrap configuration fixed for a generation. An audio and video
/// stream sharing a 90 kHz clock may share an instance; different timescales
/// require different instances. A seek larger than half the wrap period must
/// be preceded by reset() or an input with discontinuity=true. When an
/// unwrapping delta is exactly half the modulus, this implementation keeps the
/// raw epoch (it does not shift either direction); callers must use
/// reset/discontinuity when that tie is not semantically resolvable. Rescaling
/// to microseconds uses nearest integer rounding with ties away from zero.
class TimestampNormalizer final {
public:
  explicit TimestampNormalizer(TimestampConfig config) noexcept;

  /// On success, replaces `output`; on invalid input or overflow, neither
  /// the output nor the unwrap anchor is changed. Rescaling uses nearest
  /// integer rounding with ties away from zero, applied symmetrically to
  /// positive and negative timestamps.
  [[nodiscard]] NormalizeStatus normalize(const TimestampInput &input,
                                          TimestampOutput &output) noexcept;
  void reset() noexcept;

  [[nodiscard]] bool valid() const noexcept { return valid_; }

private:
  TimestampConfig config_{};
  bool valid_ = false;
  std::optional<std::int64_t> anchor_ticks_;
};

} // namespace kirino::time
