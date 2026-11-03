// SPDX-License-Identifier: MPL-2.0
#include "multichannel_audio.hpp"
extern "C" {
#include <libavutil/frame.h>
}

namespace kirino::decode {
namespace {
struct Reader {
  std::span<const uint8_t> bytes;
  size_t bits, at = 0;

  explicit Reader(std::span<const uint8_t> b) : bytes(b), bits(b.size() * 8) {}

  Reader(std::span<const uint8_t> b, size_t count)
      : bytes(b), bits(std::min(count, b.size() * 8)) {}

  size_t left() const { return bits - at; }

  bool read(unsigned count, uint32_t &value) {
    if (count > 32 || count > left())
      return false;
    value = 0;
    for (unsigned i = 0; i < count; ++i, ++at)
      value = value << 1 | ((bytes[at / 8] >> (7 - at % 8)) & 1u);
    return true;
  }

  bool skip(size_t count) {
    if (count > left())
      return false;
    at += count;
    return true;
  }
};

// ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d) audio_chans_table.
unsigned audio_chans(unsigned configuration) {
  switch (configuration) {
  case 1:
  case 2:
  case 3:
  case 4:
  case 5:
  case 6:
    return configuration;
  case 7:
  case 12:
  case 14:
    return 8;
  case 11:
    return 7;
  case 13:
    return 24;
  default:
    return 0;
  }
}

std::optional<B32Extension> extension_at(std::span<const uint8_t> tail, unsigned configuration) {
  Reader r(tail);
  B32Extension out;
  uint32_t value = 0;
  if (!r.read(1, value))
    return std::nullopt;
  out.coefficients = value != 0;
  if (out.coefficients) {
    for (size_t i = 0; i < 6; ++i) {
      if (!r.read(i < 5 ? 3 : 4, value))
        return std::nullopt;
      out.index[i] = uint8_t(value);
    }
    if (!r.read(4, value) || value)
      return std::nullopt;
  } else if (!r.read(7, value) || value) {
    return std::nullopt;
  }
  if (!r.left())
    return out; // Written without ext_dialogue_status.
  if (!r.read(1, value))
    return std::nullopt;
  out.dialogue = value != 0;
  if (out.dialogue) {
    const unsigned chans = audio_chans(configuration);
    // chn_bits for a power-of-two channel count depends on how ceil() is
    // read; only counts where both readings agree are accepted.
    if (!chans || (chans & (chans - 1)) == 0)
      return std::nullopt;
    const unsigned chn_bits = unsigned(std::ceil(std::log2(double(chans))));
    uint32_t dialogue = 0, comment = 0, additional = 0;
    if (!r.read(chn_bits, dialogue) || !r.skip(3 + 3 + 24) || !r.read(8, comment) ||
        !r.skip(size_t(comment) * 8))
      return std::nullopt;
    for (uint32_t i = 0; i < dialogue; ++i)
      if (!r.skip(chn_bits + 4))
        return std::nullopt;
    if (!r.read(4, additional))
      return std::nullopt;
    for (uint32_t i = 0; i < additional; ++i)
      if (!r.skip(24) || !r.read(8, comment) || !r.skip(size_t(comment) * 8))
        return std::nullopt;
  }
  // byte_alignment() counts from ext_dialogue_status, which starts on a byte.
  if (r.at % 8 && !r.skip(8 - r.at % 8))
    return std::nullopt;
  if (r.left())
    return std::nullopt;
  return out;
}

bool same(const KirinoAudioMix &a, const KirinoAudioMix &b) {
  return a.surround_origin == b.surround_origin && a.surround_resolved == b.surround_resolved &&
         a.surround_index[0] == b.surround_index[0] && a.surround_index[1] == b.surround_index[1] &&
         a.surround_index[2] == b.surround_index[2] && a.surround_index[3] == b.surround_index[3] &&
         a.surround_index[4] == b.surround_index[4] && a.surround_index[5] == b.surround_index[5] &&
         a.stereo_origin == b.stereo_origin && a.stereo_center == b.stereo_center &&
         a.stereo_surround == b.stereo_surround;
}

void set_surround(KirinoAudioMix &mix, const std::array<uint8_t, 6> &index) {
  mix.surround_resolved = true;
  for (size_t i = 0; i < 6; ++i) {
    mix.surround_index[i] = index[i];
    auto gain = i < 5 ? b32_level_gain(index[i]) : b32_lfe_gain(index[i]);
    mix.surround_resolved &= gain.has_value();
    mix.surround_gain[i] = float(gain.value_or(0));
  }
}

double decibels(double value) { return std::pow(10., value / 20.); }
} // namespace

std::optional<std::vector<AacElement>> parse_aac_elements(std::span<const uint8_t> data) {
  if (data.size() < 4 || data[0] != 1 || data[1] != 0)
    return std::nullopt;
  const size_t count = size_t(data[2]) << 8 | data[3];
  size_t at = 4;
  std::vector<AacElement> out;
  out.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (data.size() - at < 6 || data[at + 3] != 0)
      return std::nullopt;
    AacElement e{
        data[at], data[at + 1], data[at + 2], uint16_t(data[at + 4] << 8 | data[at + 5]), {}};
    at += 6;
    const size_t bytes = (size_t(e.bits) + 7) / 8;
    if (e.phase > 7 || data.size() - at < bytes)
      return std::nullopt;
    e.payload = data.subspan(at, bytes);
    at += bytes;
    out.push_back(e);
  }
  if (at != data.size())
    return std::nullopt;
  return out;
}

std::optional<B32Extension> parse_b32_extension(std::span<const uint8_t> dse,
                                                unsigned configuration) {
  if (dse.size() < 2 || dse[0] != 0xbc)
    return std::nullopt;
  std::optional<B32Extension> found;
  size_t matches = 0;
  for (size_t p = 1; p < dse.size(); ++p) {
    if (dse[p] != 0xbd)
      continue;
    if (auto candidate = extension_at(dse.subspan(p + 1), configuration)) {
      found = candidate;
      ++matches;
    }
  }
  if (matches != 1)
    return std::nullopt;
  return found;
}

std::optional<std::optional<uint8_t>> parse_pce_matrix_mixdown(std::span<const uint8_t> pce,
                                                               size_t bits) {
  Reader r(pce, bits);
  uint32_t value = 0;
  // object_type, sampling_frequency_index, front/side/back element counts,
  // LFE, associated data and coupling counts.
  if (!r.skip(2 + 4 + 4 + 4 + 4 + 2 + 3 + 4))
    return std::nullopt;
  for (unsigned width : {4u, 4u}) { // mono and stereo mixdown element numbers
    if (!r.read(1, value))
      return std::nullopt;
    if (value && !r.skip(width))
      return std::nullopt;
  }
  if (!r.read(1, value))
    return std::nullopt;
  if (!value)
    return std::optional<uint8_t>{};
  if (!r.read(2, value) || !r.skip(1))
    return std::nullopt;
  return std::optional<uint8_t>{uint8_t(value)};
}

std::optional<double> b32_level_gain(uint8_t index) {
  switch (index) {
  case 0:
    return 1.;
  case 2:
    return decibels(-3);
  case 3:
    return decibels(-4.5);
  case 4:
    return decibels(-6);
  default:
    return std::nullopt;
  }
}

std::optional<double> b32_lfe_gain(uint8_t index) {
  if (index == 7)
    return decibels(-3);
  return std::nullopt;
}

double b21_surround_gain(uint8_t index) {
  switch (index & 3) {
  case 0:
    return M_SQRT1_2;
  case 1:
    return 0.5;
  case 2:
    return M_SQRT1_2 / 2;
  default:
    return 0;
  }
}

KirinoAudioMix default_mix() {
  KirinoAudioMix mix{};
  mix.surround_origin = KIRINO_MIX_DEFAULT;
  // ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d) defaults before the first DSE.
  set_surround(mix, {3, 3, 0, 4, 2, 7});
  // ARIB STD-B21 6.2.1(7-1) Set3, used without a PCE matrix mixdown.
  mix.stereo_origin = KIRINO_MIX_DEFAULT;
  mix.stereo_center = float(M_SQRT1_2);
  mix.stereo_surround = float(M_SQRT1_2);
  return mix;
}

void MixTracker::reset() { started_ = false; }

KirinoAudioMix MixTracker::update(const AVFrame *frame, KirinoAudioLayout layout) {
  auto next = current_;
  if (!started_ || layout != layout_)
    next = default_mix();
  const auto *side = frame ? av_frame_get_side_data(frame, AV_FRAME_DATA_AAC_ELEMENTS) : nullptr;
  const auto elements = side ? parse_aac_elements({side->data, side->size}) : std::nullopt;
  if (elements)
    for (const auto &e : *elements) {
      if (e.kind == 4 && layout == KIRINO_LAYOUT_22_2) {
        const auto extension = parse_b32_extension(e.payload);
        if (extension && extension->coefficients) {
          next.surround_origin = KIRINO_MIX_SIGNALLED;
          set_surround(next, extension->index);
        }
      } else if (e.kind == 5 &&
                 (layout == KIRINO_LAYOUT_5_1_SIDE || layout == KIRINO_LAYOUT_5_1_BACK)) {
        const auto mixdown = parse_pce_matrix_mixdown(e.payload, e.bits);
        if (!mixdown)
          continue;
        next.stereo_origin = mixdown->has_value() ? KIRINO_MIX_SIGNALLED : KIRINO_MIX_DEFAULT;
        next.stereo_center = float(M_SQRT1_2);
        next.stereo_surround = float(b21_surround_gain(mixdown->value_or(0)));
      }
    }
  if (!started_ || !same(next, current_))
    ++revision_;
  next.revision = revision_;
  started_ = true;
  layout_ = layout;
  current_ = next;
  return current_;
}
} // namespace kirino::decode
