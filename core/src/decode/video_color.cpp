// SPDX-License-Identifier: MPL-2.0
#include "kirino/video_color.h"

namespace {
bool supported_primaries(uint16_t code) { return code == 1 || code == 5 || code == 6 || code == 9; }

struct LumaWeights {
  float kr, kb;
};

LumaWeights luma_weights(uint16_t matrix) {
  switch (matrix) {
  case 1:
    return {0.2126f, 0.0722f};
  case 5:
  case 6:
    return {0.299f, 0.114f};
  case 9:
    return {0.2627f, 0.0593f};
  default:
    return {};
  }
}

bool supported_transfer(uint16_t code) {
  switch (code) {
  case 1:
  case 6:
  case 11:
  case 13:
  case 14:
  case 15:
  case 16:
  case 18:
    return true;
  default:
    return false;
  }
}

bool valid_storage(uint8_t range, uint8_t bit_depth) {
  return (range == 1 || range == 2) && (bit_depth == 8 || bit_depth == 10);
}

uint16_t known(uint16_t code) { return code == 2 ? 0 : code; }

constexpr KirinoVideoColorMatrix identity{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
// Linear RGB with D65 white, expressed in BT.709 primaries.
constexpr KirinoVideoColorMatrix bt470bg_to_bt709{
    {1.0440432f, -0.0440432f, 0}, {0, 1, 0}, {0, 0.0117934f, 0.9882066f}};
constexpr KirinoVideoColorMatrix smpte170m_to_bt709{{0.9395421f, 0.0501814f, 0.0102766f},
                                                    {0.0177722f, 0.9657929f, 0.0164349f},
                                                    {-0.0016216f, -0.0043697f, 1.0059913f}};
constexpr KirinoVideoColorMatrix bt2020_to_bt709{{1.6604910f, -0.5876411f, -0.0728499f},
                                                 {-0.1245505f, 1.1328999f, -0.0083494f},
                                                 {-0.0181508f, -0.1005789f, 1.1187297f}};
// BT.2087 linear BT.709 to BT.2020, used for caption composition.
constexpr KirinoVideoColorMatrix bt709_to_bt2020{
    {0.6274f, 0.3293f, 0.0433f}, {0.0691f, 0.9195f, 0.0114f}, {0.0164f, 0.0880f, 0.8956f}};
} // namespace

KirinoVideoColorCodes kirino_video_color_canonical(KirinoVideoColorCodes codes) {
  if (codes.matrix == 5)
    codes.matrix = 6;
  if (codes.transfer == 6 || codes.transfer == 14 || codes.transfer == 15)
    codes.transfer = 1;
  return codes;
}

KirinoStatus kirino_video_color_resolve(const KirinoVideoColorInput *input,
                                        KirinoVideoColorInterpretation *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!input || !valid_storage(input->attached.range, input->bit_depth))
    return KIRINO_INVALID_DATA;

  KirinoVideoColorInterpretation interpretation{};
  const auto &declared = input->declared;
  const auto &attached = input->attached;
  const auto canonical_declared = kirino_video_color_canonical(declared);
  const auto canonical_attached = kirino_video_color_canonical(attached);
  const auto choose = [&](uint8_t field, uint16_t source, uint16_t storage, bool equivalent) {
    const bool has_source = input->declared_fields & field;
    const auto original = has_source ? known(source) : uint16_t{0};
    const auto tagged = known(storage);
    if (original && tagged && !equivalent)
      interpretation.conflicting_fields |= field;
    if (!original && (!tagged || has_source))
      interpretation.inferred_fields |= field;
    return original ? original : tagged;
  };
  auto &codes = interpretation.codes;
  codes.primaries = choose(KIRINO_VIDEO_COLOR_PRIMARIES, declared.primaries, attached.primaries,
                           declared.primaries == attached.primaries);
  codes.transfer = choose(KIRINO_VIDEO_COLOR_TRANSFER, declared.transfer, attached.transfer,
                          canonical_declared.transfer == canonical_attached.transfer);
  codes.matrix = choose(KIRINO_VIDEO_COLOR_MATRIX, declared.matrix, attached.matrix,
                        canonical_declared.matrix == canonical_attached.matrix);
  codes.range = attached.range;
  if (!(input->declared_fields & KIRINO_VIDEO_COLOR_RANGE) || !declared.range)
    interpretation.inferred_fields |= KIRINO_VIDEO_COLOR_RANGE;
  else if (declared.range != codes.range)
    interpretation.conflicting_fields |= KIRINO_VIDEO_COLOR_RANGE;

  if (!codes.transfer)
    codes.transfer = 1;
  const bool hdr = codes.transfer == 16 || codes.transfer == 18;
  if (!codes.matrix)
    codes.matrix = hdr ? 9 : (codes.primaries ? codes.primaries : 1);
  if (!codes.primaries)
    codes.primaries = hdr ? 9 : codes.matrix;
  if (!supported_primaries(codes.primaries) || !luma_weights(codes.matrix).kr ||
      !supported_transfer(codes.transfer) ||
      (hdr && (codes.primaries != 9 || codes.matrix != 9 || input->bit_depth != 10)))
    return KIRINO_UNSUPPORTED;
  *out = interpretation;
  return KIRINO_OK;
}

KirinoStatus kirino_video_ycbcr_coefficients(uint16_t matrix, uint8_t range, uint8_t bit_depth,
                                             KirinoVideoYCbCrCoefficients *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!valid_storage(range, bit_depth))
    return KIRINO_INVALID_DATA;
  const auto [kr, kb] = luma_weights(matrix);
  if (!kr)
    return KIRINO_UNSUPPORTED;
  const float kg = 1 - kr - kb;
  const float cb = 2 * (1 - kb), cr = 2 * (1 - kr);
  const float scale = bit_depth == 10 ? 4 : 1;
  const float maximum = bit_depth == 10 ? 1023 : 255;
  const bool full = range == 2;
  *out = {{{kr, kg, kb}, {-kr / cb, -kg / cb, 0.5f}, {0.5f, -kg / cr, -kb / cr}},
          full ? 0 : 16 * scale,
          full ? maximum : 219 * scale,
          128 * scale,
          full ? maximum : 224 * scale,
          maximum};
  return KIRINO_OK;
}

KirinoStatus kirino_video_linear_gamut(uint16_t source, uint16_t destination,
                                       KirinoVideoColorMatrix *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!supported_primaries(source) || !supported_primaries(destination))
    return KIRINO_UNSUPPORTED;
  if (source == destination)
    *out = identity;
  else if (source == 1 && destination == 9)
    *out = bt709_to_bt2020;
  else if (destination == 1) {
    switch (source) {
    case 5:
      *out = bt470bg_to_bt709;
      break;
    case 6:
      *out = smpte170m_to_bt709;
      break;
    case 9:
      *out = bt2020_to_bt709;
      break;
    }
  } else
    return KIRINO_UNSUPPORTED;
  return KIRINO_OK;
}
