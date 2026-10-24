// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "adts_inspection.hpp"
#include "kirino/catalog.h"
extern "C" {
#include <libavutil/channel_layout.h>
}

namespace kirino::demux {
struct AacPresentation {
  KirinoAudioPresentationLayout layout = KIRINO_AUDIO_LAYOUT_UNKNOWN;
  uint32_t channels = 0, sample_rate = 0;
  uint64_t mask = 0;
  bool operator==(const AacPresentation &) const = default;
};

namespace aac {
struct BitReader {
  std::span<const uint8_t> bytes;
  size_t bit = 0;

  bool read(unsigned count, uint32_t &value) noexcept {
    if (count > 32 || bit > bytes.size() * 8 || count > bytes.size() * 8 - bit)
      return false;
    value = 0;
    for (unsigned i = 0; i < count; ++i, ++bit)
      value = (value << 1) | ((bytes[bit / 8] >> (7 - bit % 8)) & 1);
    return true;
  }

  bool skip_bytes(uint32_t count) noexcept {
    if (count > (bytes.size() * 8 - bit) / 8)
      return false;
    bit += size_t(count) * 8;
    return true;
  }

  bool align() noexcept {
    uint32_t ignored;
    return read(unsigned((8 - bit % 8) % 8), ignored);
  }
};

inline bool leading_pce(BitReader &reader) noexcept {
  for (;;) {
    uint32_t id = 0, value = 0, count = 0, align = 0;
    if (!reader.read(3, id))
      return false;
    if (id == 5)
      return true;
    if (id == 4) {
      if (!reader.read(4, value) || !reader.read(1, align) || !reader.read(8, count))
        return false;
      if (count == 255) {
        if (!reader.read(8, value))
          return false;
        count += value;
      }
      if (align && !reader.align())
        return false;
    } else if (id == 6) {
      if (!reader.read(4, count))
        return false;
      if (count == 15) {
        if (!reader.read(8, value))
          return false;
        count = 14 + value;
      }
    } else {
      // Coded audio cannot be traversed without parsing spectral syntax.
      return false;
    }
    if (!reader.skip_bytes(count))
      return false;
  }
}

inline std::optional<AacPresentation> program_config(std::span<const uint8_t> raw, uint8_t profile,
                                                     uint8_t frequency, uint32_t rate) noexcept {
  BitReader reader{raw};
  if (!leading_pce(reader))
    return std::nullopt;
  uint32_t value = 0, object = 0, sampling = 0;
  if (!reader.read(4, value) || !reader.read(2, object) || !reader.read(4, sampling) ||
      object != profile || sampling != frequency)
    return std::nullopt;
  uint32_t front = 0, side = 0, back = 0, lfe = 0, assoc = 0, cc = 0;
  if (!reader.read(4, front) || !reader.read(4, side) || !reader.read(4, back) ||
      !reader.read(2, lfe) || !reader.read(3, assoc) || !reader.read(4, cc))
    return std::nullopt;
  for (unsigned width : {4u, 4u, 3u}) {
    if (!reader.read(1, value))
      return std::nullopt;
    if (value && !reader.read(width, value))
      return std::nullopt;
  }
  std::array<std::array<bool, 16>, 3> tags{};
  uint32_t channels = 0, front_sce = 0, front_cpe = 0, back_cpe = 0;
  auto elements = [&](uint32_t count, unsigned group) {
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t cpe = 0, tag = 0;
      if (group != 3 && !reader.read(1, cpe))
        return false;
      if (!reader.read(4, tag))
        return false;
      auto type = group == 3 ? 2u : cpe;
      if (tags[type][tag])
        return false;
      tags[type][tag] = true;
      channels += cpe ? 2 : 1;
      if (group == 0) {
        front_sce += !cpe;
        front_cpe += cpe;
      }
      if (group == 2)
        back_cpe += cpe;
    }
    return true;
  };
  if (!elements(front, 0) || !elements(side, 1) || !elements(back, 2) || !elements(lfe, 3))
    return std::nullopt;
  for (uint32_t i = 0; i < assoc; ++i)
    if (!reader.read(4, value))
      return std::nullopt;
  if (cc || !channels || channels > 8 || !reader.align() || !reader.read(8, value) ||
      !reader.skip_bytes(value))
    return std::nullopt;
  AacPresentation result{KIRINO_AUDIO_LAYOUT_OTHER, channels, rate, 0};
  if (!side && !back && !lfe && !assoc) {
    if (front == 2 && front_sce == 2)
      result.layout = KIRINO_AUDIO_DUAL_MONO;
    if (front == 1 && front_sce == 1) {
      result.layout = KIRINO_AUDIO_MONO;
      result.mask = AV_CH_LAYOUT_MONO;
    }
    if (front == 1 && front_cpe == 1) {
      result.layout = KIRINO_AUDIO_STEREO;
      result.mask = AV_CH_LAYOUT_STEREO;
    }
  } else if (front == 2 && front_sce == 1 && front_cpe == 1 && !side && back == 1 &&
             back_cpe == 1 && lfe == 1 && !assoc) {
    result.layout = KIRINO_AUDIO_SURROUND_5_1;
    result.mask = AV_CH_LAYOUT_5POINT1_BACK;
  }
  return result;
}
} // namespace aac

struct AacHeaderState {
  AacPresentation presentation;
  uint8_t profile = 0, frequency = 0, channel_config = 0;

  void observe(std::span<const uint8_t> data) noexcept {
    if (data.size() > 1024 * 1024)
      return;
    while (!data.empty()) {
      auto frame = inspect_adts(data);
      if (!frame)
        return;
      const auto next_profile = uint8_t(data[2] >> 6);
      const auto next_frequency = uint8_t((data[2] >> 2) & 15);
      if (profile != next_profile || frequency != next_frequency ||
          channel_config != frame->channel_config)
        presentation = {};
      profile = next_profile;
      frequency = next_frequency;
      channel_config = uint8_t(frame->channel_config);
      presentation.sample_rate = frame->sample_rate;
      if (frame->channel_config) {
        constexpr uint64_t masks[] = {0,
                                      AV_CH_LAYOUT_MONO,
                                      AV_CH_LAYOUT_STEREO,
                                      AV_CH_LAYOUT_SURROUND,
                                      AV_CH_LAYOUT_4POINT0,
                                      AV_CH_LAYOUT_5POINT0_BACK,
                                      AV_CH_LAYOUT_5POINT1_BACK,
                                      AV_CH_LAYOUT_7POINT1_WIDE_BACK};
        const auto config = frame->channel_config;
        presentation.channels = config == 7 ? 8 : config;
        presentation.mask = masks[config];
        presentation.layout = config == 1   ? KIRINO_AUDIO_MONO
                              : config == 2 ? KIRINO_AUDIO_STEREO
                              : config == 6 ? KIRINO_AUDIO_SURROUND_5_1
                                            : KIRINO_AUDIO_LAYOUT_OTHER;
      } else {
        const size_t header = (data[1] & 1) ? 7 : 9;
        auto pce = aac::program_config(data.subspan(header, frame->size - header), profile,
                                       frequency, frame->sample_rate);
        if (pce)
          presentation = *pce;
      }
      data = data.subspan(frame->size);
    }
  }
};

struct AacTrackHeader {
  KirinoTrackID id{};
  uint64_t epoch = 0;
  AacHeaderState state;
};
} // namespace kirino::demux
