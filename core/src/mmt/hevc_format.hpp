// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/catalog.h"
#include "mmt/sample.hpp"
#include <cstdint>
#include <optional>
#include <span>

namespace kirino::mmt {
struct HEVCFormat {
  int32_t width = 0, height = 0;
  KirinoCapability capability{};
  KirinoCodecMetadata codec_metadata{};
  KirinoFrameRateMetadata nominal_frame_rate{};
};

// Reads the format of a complete Annex B access unit without decoding it.
// Nil when the unit does not carry the parameter sets of its slices.
std::optional<HEVCFormat> parse_hevc_format(std::span<const uint8_t>, Budget &);
} // namespace kirino::mmt
