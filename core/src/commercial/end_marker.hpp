// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <span>

namespace kirino::commercial {
inline constexpr uint64_t kMaxEndMarkerBytes = 8 * 1024 * 1024;
// A complete negative scan also reads the rest of the interval.
inline constexpr uint64_t kMaxCompleteEndMarkerBytes = 2 * kMaxEndMarkerBytes;

struct EndMarkerInterval {
  int64_t first_us, last_us;
};

// Partial means that no end was seen, but the clock did not cover the interval.
enum class EndMarkerStatus { unavailable, partial, absent, confirmed };

// Intermediate candidates require a newly accepted end, not a stale retransmission.
EndMarkerStatus check_break_end_marker(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                                       uint16_t audio_pid, EndMarkerInterval interval,
                                       bool fresh_only);
} // namespace kirino::commercial
