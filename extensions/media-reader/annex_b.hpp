// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "recording.hpp"
#include <optional>

namespace kirino::media_reader {

class AnnexBVideo {
public:
  explicit AnnexBVideo(KirinoCodec codec) : hevc_(codec == KIRINO_CODEC_HEVC) {}

  // A successful skip leaves payload empty. The first sample and later format changes supply format.
  KirinoStatus convert(std::span<const uint8_t> run_config, std::span<const uint8_t> bytes,
                       int64_t pts, size_t available, Sample &sample, std::vector<uint8_t> &payload,
                       CMFormatDescriptionRef *format, bool retain_starting_leading,
                       bool resume_after_loss);

private:
  bool hevc_;
  std::vector<std::vector<uint8_t>> parameter_sets_;
  std::optional<int64_t> no_rasl_irap_pts_;
};

} // namespace kirino::media_reader
