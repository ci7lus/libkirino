// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <kirino/decode.h>
#include <optional>
#include <span>
#include <vector>
struct AVFrame;

namespace kirino::decode {
// One record of AV_FRAME_DATA_AAC_ELEMENTS (layout version 1).
struct AacElement {
  uint8_t kind, tag, phase;
  uint16_t bits;
  std::span<const uint8_t> payload;
};

// Nullopt when the side data does not follow layout version 1 exactly.
std::optional<std::vector<AacElement>> parse_aac_elements(std::span<const uint8_t>);

// ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d): the extension appended to
// MPEG4_ancillary_data() of a DSE.
struct B32Extension {
  bool coefficients = false;      // ext_downmixing_level_status2
  std::array<uint8_t, 6> index{}; // dmix_c, d, e, f, g, l
  bool dialogue = false;          // ext_dialogue_status, when present
  bool operator==(const B32Extension &) const = default;
};

// The DSE must start with ancillary_data_sync 0xBC. The extension is found at
// the end of the payload: exactly one ancillary_data_sync2 0xBD position must
// yield a well-formed extension that ends with the payload. Streams written
// before ext_dialogue_status was added end right after the downmix fields;
// both forms are accepted. Nullopt is malformed or absent.
std::optional<B32Extension> parse_b32_extension(std::span<const uint8_t> dse,
                                                unsigned channel_configuration = 13);
// matrix_mixdown_idx of a raw PCE payload starting at object_type: inner
// nullopt when matrix_mixdown_idx_present is zero, outer when truncated.
std::optional<std::optional<uint8_t>> parse_pce_matrix_mixdown(std::span<const uint8_t> pce,
                                                               size_t bits);

// Index values whose gains ARIB STD-B32 v3.5 Part 2 6.2.3(3)(c),(d) print:
// Table AMD4.8 000 0 dB, 010 -3 dB, 011 -4.5 dB, 100 -6 dB and Table AMD4.9
// 0111 -3 dB. Other values need the ISO/IEC 14496-3 AMD 4 tables.
std::optional<double> b32_level_gain(uint8_t index);
std::optional<double> b32_lfe_gain(uint8_t index);
// ARIB STD-B21 6.2.1(7-1) Table 6-DM1 k for matrix_mixdown_idx.
double b21_surround_gain(uint8_t index);

KirinoAudioMix default_mix();

// Decoder-scoped effective mix. Revisions are monotonic across reset.
class MixTracker {
public:
  KirinoAudioMix update(const AVFrame *, KirinoAudioLayout);
  void reset();

private:
  KirinoAudioMix current_ = default_mix();
  KirinoAudioLayout layout_ = KIRINO_LAYOUT_UNKNOWN;
  uint64_t revision_ = 0;
  bool started_ = false;
};

// Explicit downmix matrices, row-major [output][input] with the input
// columns in the frame's decoded channel order. Surround output order is
// FL FR FC LFE SL SR; stereo is FL FR. Every source position needed by the
// law must be present exactly once, otherwise nullopt.
enum class MixTarget { surround, stereo };
inline constexpr size_t mix_inputs = 24;
using MixMatrix = std::array<double, 6 * mix_inputs>;

inline std::optional<MixMatrix> downmix_matrix(const KirinoAudioMix &mix,
                                               const KirinoAudioChannel *order, int count,
                                               KirinoAudioLayout layout, MixTarget target) {
  if (!order || count < 1 || size_t(count) > mix_inputs)
    return std::nullopt;
  auto column = [&](KirinoAudioChannel channel) -> int {
    int found = -1;
    for (int i = 0; i < count; ++i)
      if (order[i] == channel) {
        if (found >= 0)
          return -2;
        found = i;
      }
    return found;
  };
  // 5.1 intermediate rows: FL FR FC LFE SL SR.
  std::array<std::array<double, mix_inputs>, 6> surround{};
  bool ok = true;
  auto add = [&](int row, KirinoAudioChannel channel, double gain) {
    const int c = column(channel);
    if (c < 0) {
      ok = false;
      return;
    }
    surround[size_t(row)][size_t(c)] += gain;
  };
  if (layout == KIRINO_LAYOUT_22_2) {
    if (count != 24 || !mix.surround_resolved)
      return std::nullopt;
    const double g1 = mix.surround_gain[0], g2 = mix.surround_gain[1], g3 = mix.surround_gain[2],
                 g4 = mix.surround_gain[3], g5 = mix.surround_gain[4], g6 = mix.surround_gain[5];
    // ARIB STD-B32 v3.5 Part 2 6.2.3(3)(d), printed p.261.
    add(2, KIRINO_CHANNEL_FRONT_CENTER, 1);
    add(2, KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER, g1);
    add(2, KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER, g1);
    add(2, KIRINO_CHANNEL_TOP_FRONT_CENTER, g3);
    add(2, KIRINO_CHANNEL_TOP_CENTER, g3 * g4);
    add(2, KIRINO_CHANNEL_BOTTOM_FRONT_CENTER, g3);
    for (int right = 0; right < 2; ++right) {
      const int front = right, side = 4 + right;
      const auto pick = [&](KirinoAudioChannel l, KirinoAudioChannel r) { return right ? r : l; };
      add(front, pick(KIRINO_CHANNEL_FRONT_LEFT, KIRINO_CHANNEL_FRONT_RIGHT), 1);
      add(front, pick(KIRINO_CHANNEL_FRONT_LEFT_OF_CENTER, KIRINO_CHANNEL_FRONT_RIGHT_OF_CENTER),
          g1);
      add(front, pick(KIRINO_CHANNEL_SIDE_LEFT, KIRINO_CHANNEL_SIDE_RIGHT), g2);
      add(front, pick(KIRINO_CHANNEL_TOP_FRONT_LEFT, KIRINO_CHANNEL_TOP_FRONT_RIGHT), g3);
      add(front, pick(KIRINO_CHANNEL_TOP_SIDE_LEFT, KIRINO_CHANNEL_TOP_SIDE_RIGHT), g3 * g2);
      add(front, pick(KIRINO_CHANNEL_BOTTOM_FRONT_LEFT, KIRINO_CHANNEL_BOTTOM_FRONT_RIGHT), g3);
      add(side, pick(KIRINO_CHANNEL_BACK_LEFT, KIRINO_CHANNEL_BACK_RIGHT), 1);
      add(side, KIRINO_CHANNEL_BACK_CENTER, g5);
      add(side, pick(KIRINO_CHANNEL_SIDE_LEFT, KIRINO_CHANNEL_SIDE_RIGHT), g2);
      add(side, pick(KIRINO_CHANNEL_TOP_BACK_LEFT, KIRINO_CHANNEL_TOP_BACK_RIGHT), g3);
      add(side, KIRINO_CHANNEL_TOP_BACK_CENTER, g3 * g5);
      add(side, pick(KIRINO_CHANNEL_TOP_SIDE_LEFT, KIRINO_CHANNEL_TOP_SIDE_RIGHT), g3 * g2);
      add(side, KIRINO_CHANNEL_TOP_CENTER, g3 * g4);
    }
    add(3, KIRINO_CHANNEL_LFE, g6);
    add(3, KIRINO_CHANNEL_LFE2, g6);
  } else if (layout == KIRINO_LAYOUT_5_1_SIDE || layout == KIRINO_LAYOUT_5_1_BACK) {
    if (count != 6 || target != MixTarget::stereo)
      return std::nullopt;
    const bool back = layout == KIRINO_LAYOUT_5_1_BACK;
    add(0, KIRINO_CHANNEL_FRONT_LEFT, 1);
    add(1, KIRINO_CHANNEL_FRONT_RIGHT, 1);
    add(2, KIRINO_CHANNEL_FRONT_CENTER, 1);
    add(3, KIRINO_CHANNEL_LFE, 1);
    add(4, back ? KIRINO_CHANNEL_BACK_LEFT : KIRINO_CHANNEL_SIDE_LEFT, 1);
    add(5, back ? KIRINO_CHANNEL_BACK_RIGHT : KIRINO_CHANNEL_SIDE_RIGHT, 1);
  } else {
    return std::nullopt;
  }
  if (!ok)
    return std::nullopt;
  MixMatrix out{};
  if (target == MixTarget::surround) {
    for (size_t r = 0; r < 6; ++r)
      for (size_t c = 0; c < mix_inputs; ++c)
        out[r * mix_inputs + c] = surround[r][c];
    return out;
  }
  // ARIB STD-B21 6.2.1(7-1): Lt = L + c*C + k*Ls, Rt = R + c*C + k*Rs.
  // LFE does not contribute (Table 6-DM1 note 3).
  const double c = mix.stereo_center, k = mix.stereo_surround;
  for (size_t col = 0; col < mix_inputs; ++col) {
    out[col] = surround[0][col] + c * surround[2][col] + k * surround[4][col];
    out[mix_inputs + col] = surround[1][col] + c * surround[2][col] + k * surround[5][col];
  }
  return out;
}
} // namespace kirino::decode
