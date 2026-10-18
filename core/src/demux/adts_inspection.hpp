// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "timing/timestamp_domain.hpp"
extern "C" {
#include <libavcodec/adts_parser.h>
}
#include <array>
#include <optional>
#include <span>

namespace kirino::demux {
struct AdtsFrame {
  uint32_t sample_rate, channel_config, samples;
  size_t size;
};

inline std::optional<AdtsFrame> inspect_adts(std::span<const uint8_t> data) noexcept {
  if (data.size() < AV_AAC_ADTS_HEADER_SIZE || data[0] != 0xff || (data[1] & 0xf6) != 0xf0)
    return std::nullopt;
  constexpr std::array<uint32_t, 13> rates{96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                           22050, 16000, 12000, 11025, 8000,  7350};
  auto frequency = (data[2] >> 2) & 15u;
  size_t header_size = (data[1] & 1) ? 7 : 9;
  // Multiple CRC-protected blocks have additional position/CRC fields. Keep
  // that profile unknown until those fields are inspected.
  if (!(data[1] & 1) && (data[6] & 3))
    return std::nullopt;
  auto size = size_t(((data[3] & 3) << 11) | (data[4] << 3) | (data[5] >> 5));
  if (frequency >= rates.size() || data.size() < header_size || size <= header_size ||
      size > data.size())
    return std::nullopt;
  uint32_t samples = 0;
  uint8_t frames = 0;
  if (av_adts_header_parse(data.data(), &samples, &frames) < 0 || !samples || !frames)
    return std::nullopt;
  return AdtsFrame{rates[frequency], uint32_t(((data[2] & 1) << 2) | (data[3] >> 6)), samples,
                   size};
}

inline std::optional<int64_t> adts_duration(std::span<const uint8_t> data) noexcept {
  if (data.empty() || data.size() > 1024 * 1024)
    return std::nullopt;
  uint64_t samples = 0;
  uint32_t rate = 0;
  while (!data.empty()) {
    auto frame = inspect_adts(data);
    if (!frame || (rate && rate != frame->sample_rate))
      return std::nullopt;
    rate = frame->sample_rate;
    samples += frame->samples;
    data = data.subspan(frame->size);
  }
  int64_t result = 0;
  if (samples > uint64_t(INT64_MAX) ||
      !time::rescale_to_microseconds(int64_t(samples), {1, rate}, result))
    return std::nullopt;
  return result;
}
} // namespace kirino::demux
