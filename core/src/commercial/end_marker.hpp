// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <span>

namespace kirino::commercial {
inline constexpr uint64_t kMaxEndMarkerBytes = 8 * 1024 * 1024;

struct EndMarkerInterval {
  int64_t first_us, last_us;
};

bool has_break_end_marker(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                          uint16_t audio_pid, EndMarkerInterval interval);
// Intermediate candidates require a newly accepted end, not a stale retransmission.
bool has_fresh_break_end_marker(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                                uint16_t audio_pid, EndMarkerInterval interval);
} // namespace kirino::commercial
