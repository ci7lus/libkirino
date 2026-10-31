// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "mmt/initialization.hpp"

namespace kirino::mmt {
enum class LATMHeaderReason {
  acquired_crc_unverified,
  incomplete,
  malformed,
  unsupported,
  missing_configuration,
  limit,
  cancelled,
  deadline
};

struct LATMHeader {
  struct Element {
    uint8_t region = 0, kind = 0, tag = 0;
  };

  uint8_t channel_configuration = 0, channels = 0, crc = 0, element_count = 0;
  uint32_t sample_rate = 0, frame_samples = 0;
  size_t asc_begin_bit = 0, asc_end_bit = 0, payload_begin_bit = 0, payload_bytes = 0;
  std::array<Element, 48> elements{};
};

struct LATMHeaderResult {
  LATMHeaderReason reason = LATMHeaderReason::malformed;
  LATMHeader header{};
};

LATMHeaderResult inspect_latm_header(std::span<const uint8_t>,
                                     const InitializationWork & = {}) noexcept;
} // namespace kirino::mmt
