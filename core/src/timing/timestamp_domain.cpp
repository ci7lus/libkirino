// SPDX-License-Identifier: MPL-2.0
#include "timestamp_domain.hpp"

#include <array>
#include <limits>

namespace kirino::time {
namespace {

struct WideUnsigned {
  std::array<std::uint32_t, 4> limbs{}; // little-endian, 128 bits
};

WideUnsigned multiply(std::uint64_t lhs, std::uint64_t rhs) noexcept {
  WideUnsigned result;
  const std::array<std::uint32_t, 2> left{static_cast<std::uint32_t>(lhs),
                                          static_cast<std::uint32_t>(lhs >> 32)};
  const std::array<std::uint32_t, 2> right{static_cast<std::uint32_t>(rhs),
                                           static_cast<std::uint32_t>(rhs >> 32)};
  for (std::size_t i = 0; i < 2; ++i) {
    std::uint64_t carry = 0;
    for (std::size_t j = 0; j < 2; ++j) {
      const std::size_t index = i + j;
      const std::uint64_t value =
          static_cast<std::uint64_t>(left[i]) * right[j] + result.limbs[index] + carry;
      result.limbs[index] = static_cast<std::uint32_t>(value);
      carry = value >> 32;
    }
    std::size_t index = i + 2;
    while (carry != 0 && index < result.limbs.size()) {
      const std::uint64_t value = static_cast<std::uint64_t>(result.limbs[index]) + carry;
      result.limbs[index] = static_cast<std::uint32_t>(value);
      carry = value >> 32;
      ++index;
    }
  }
  return result;
}

bool divide(const WideUnsigned &value, std::uint32_t divisor, std::uint64_t &quotient_out,
            std::uint32_t &remainder) noexcept {
  WideUnsigned quotient;
  std::uint64_t rest = 0;
  for (std::size_t index = value.limbs.size(); index-- > 0;) {
    const std::uint64_t current = (rest << 32) | value.limbs[index];
    quotient.limbs[index] = static_cast<std::uint32_t>(current / divisor);
    rest = current % divisor;
  }
  remainder = static_cast<std::uint32_t>(rest);
  if (quotient.limbs[2] != 0 || quotient.limbs[3] != 0)
    return false;
  quotient_out = static_cast<std::uint64_t>(quotient.limbs[0]) |
                 (static_cast<std::uint64_t>(quotient.limbs[1]) << 32);
  return true;
}

} // namespace

bool compare_fractions(std::uint64_t left_numerator, std::uint64_t left_denominator,
                       std::uint64_t right_numerator, std::uint64_t right_denominator,
                       int &order) noexcept {
  if (!left_denominator || !right_denominator)
    return false;
  const auto left = multiply(left_numerator, right_denominator);
  const auto right = multiply(right_numerator, left_denominator);
  for (std::size_t i = left.limbs.size(); i-- > 0;) {
    if (left.limbs[i] == right.limbs[i])
      continue;
    order = left.limbs[i] < right.limbs[i] ? -1 : 1;
    return true;
  }
  order = 0;
  return true;
}

bool rescale_to_microseconds(std::int64_t ticks, TimeBase base,
                             std::int64_t &microseconds) noexcept {
  if (base.numerator == 0 || base.denominator == 0)
    return false;
  const bool negative = ticks < 0;
  const std::uint64_t magnitude =
      negative ? static_cast<std::uint64_t>(-(ticks + 1)) + 1 : static_cast<std::uint64_t>(ticks);
  const auto factor = static_cast<std::uint64_t>(base.numerator) * 1'000'000ULL;
  const WideUnsigned product = multiply(magnitude, factor);
  std::uint32_t remainder = 0;
  std::uint64_t quotient = 0;
  if (!divide(product, base.denominator, quotient, remainder))
    return false;
  const auto twice_remainder = static_cast<std::uint64_t>(remainder) * 2;
  if (twice_remainder > base.denominator || twice_remainder == base.denominator) {
    if (quotient == std::numeric_limits<std::uint64_t>::max())
      return false;
    ++quotient; // nearest, ties away from zero (symmetric for +/- values)
  }
  if (negative) {
    constexpr std::uint64_t minimum_magnitude = std::uint64_t{1} << 63;
    if (quotient > minimum_magnitude)
      return false;
    microseconds = quotient == minimum_magnitude ? std::numeric_limits<std::int64_t>::min()
                                                 : -static_cast<std::int64_t>(quotient);
  } else {
    if (quotient > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      return false;
    microseconds = static_cast<std::int64_t>(quotient);
  }
  return true;
}

namespace {

bool valid_raw(std::int64_t raw, std::optional<std::uint8_t> wrap_bits) noexcept {
  if (!wrap_bits)
    return true;
  (void)raw;
  return *wrap_bits >= 1 && *wrap_bits <= 62;
}

bool add_checked(std::int64_t lhs, std::int64_t rhs, std::int64_t &result) noexcept {
  if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
      (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs))
    return false;
  result = lhs + rhs;
  return true;
}

bool unwrap_near(std::int64_t raw, std::int64_t reference, std::uint8_t bits,
                 std::int64_t &result) noexcept {
  const std::int64_t modulus = static_cast<std::int64_t>(std::uint64_t{1} << bits);
  if (raw < 0 || raw >= modulus) {
    result = raw;
    return true;
  }
  const std::int64_t half = modulus / 2;
  std::int64_t remainder = reference % modulus;
  if (remainder < 0)
    remainder += modulus;
  std::int64_t delta = raw - remainder;
  if (delta > half)
    delta -= modulus;
  else if (delta < -half)
    delta += modulus;
  return add_checked(reference, delta, result);
}

} // namespace

TimestampNormalizer::TimestampNormalizer(TimestampConfig config) noexcept
    : config_(config),
      valid_(config.time_base.numerator != 0 && config.time_base.denominator != 0 &&
             (!config.wrap_bits || (*config.wrap_bits >= 1 && *config.wrap_bits <= 62))) {}

NormalizeStatus TimestampNormalizer::normalize(const TimestampInput &input,
                                               TimestampOutput &output) noexcept {
  if (!valid_)
    return NormalizeStatus::invalid_argument;
  if (input.duration_ticks &&
      (*input.duration_ticks < 0 || !valid_raw(*input.duration_ticks, std::nullopt))) {
    return NormalizeStatus::invalid_argument;
  }
  if ((input.pts_ticks && !valid_raw(*input.pts_ticks, config_.wrap_bits)) ||
      (input.dts_ticks && !valid_raw(*input.dts_ticks, config_.wrap_bits))) {
    return NormalizeStatus::invalid_argument;
  }

  std::optional<std::int64_t> anchor = input.discontinuity ? std::nullopt : anchor_ticks_;
  std::optional<std::int64_t> pts;
  std::optional<std::int64_t> dts;
  const auto wrap = config_.wrap_bits;
  if (input.dts_ticks) {
    if (wrap && anchor) {
      std::int64_t unwrapped = 0;
      if (!unwrap_near(*input.dts_ticks, *anchor, *wrap, unwrapped))
        return NormalizeStatus::overflow;
      dts = unwrapped;
    } else {
      dts = *input.dts_ticks;
    }
    if (input.pts_ticks) {
      if (wrap) {
        std::int64_t aligned = 0;
        if (!unwrap_near(*input.pts_ticks, *dts, *wrap, aligned))
          return NormalizeStatus::overflow;
        pts = aligned;
      } else {
        pts = *input.pts_ticks;
      }
    }
    anchor = dts;
  } else if (input.pts_ticks) {
    if (wrap && anchor) {
      std::int64_t unwrapped = 0;
      if (!unwrap_near(*input.pts_ticks, *anchor, *wrap, unwrapped))
        return NormalizeStatus::overflow;
      pts = unwrapped;
    } else {
      pts = *input.pts_ticks;
    }
    anchor = pts;
  }

  TimestampOutput candidate;
  candidate.pts_ticks = pts;
  candidate.dts_ticks = dts;
  candidate.duration_ticks = input.duration_ticks;
  if (pts) {
    std::int64_t value = 0;
    if (!rescale_to_microseconds(*pts, config_.time_base, value))
      return NormalizeStatus::overflow;
    candidate.pts_us = value;
  }
  if (dts) {
    std::int64_t value = 0;
    if (!rescale_to_microseconds(*dts, config_.time_base, value))
      return NormalizeStatus::overflow;
    candidate.dts_us = value;
  }
  if (input.duration_ticks) {
    std::int64_t value = 0;
    if (!rescale_to_microseconds(*input.duration_ticks, config_.time_base, value))
      return NormalizeStatus::overflow;
    candidate.duration_us = value;
  }
  output = candidate;
  anchor_ticks_ = anchor;
  return NormalizeStatus::ok;
}

void TimestampNormalizer::reset() noexcept { anchor_ticks_.reset(); }

} // namespace kirino::time
