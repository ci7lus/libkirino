// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "commercial/grid_walk.hpp"
#include "kirino/commercial.h"
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kirino::commercial {
// Audio range of a decoded window, and the silences closed inside it.
struct WindowResult {
  int64_t first_us = 0, last_us = 0;
  bool continuous_audio = true;
  uint16_t audio_pid = 0;
  std::vector<ProbeSilence> silences;
  // A quiet run still open at the window's end, whatever its length so far.
  std::optional<int64_t> open_silence_start_us;
  // End of a quiet run that begins at the window's first audio and closes
  // inside the window. Its true start and center are unknown, so that run is
  // not in silences.
  std::optional<int64_t> open_head_end_us;
};

// Decodes a TS byte window, audio only. Times are moved to the value congruent
// modulo 2^33 ticks nearest expected_us. Nothing is returned for a window that
// holds no PMT for the service or no audio.
std::optional<WindowResult> decode_window(std::span<const uint8_t> bytes, uint16_t ts_service_id,
                                          uint16_t audio_pid, int64_t expected_us);
// Finds the end of a break with short reads, as kirino_commercial_walk does for
// a request whose limits are already checked.
void run_walk(const KirinoCommercialWalkRequest &request, const KirinoCommercialReader &reader,
              KirinoCommercialWalkResult &result);
} // namespace kirino::commercial
