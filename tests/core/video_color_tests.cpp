// SPDX-License-Identifier: MPL-2.0
#include "check.hpp"
#include "kirino/video_color.h"
#include <cmath>

static void preserves_declared_codes_and_reports_conflicts() {
  KirinoVideoColorInput input{{0, 14, 5, 2},
                              {1, 1, 6, 1},
                              KIRINO_VIDEO_COLOR_PRIMARIES | KIRINO_VIDEO_COLOR_TRANSFER |
                                  KIRINO_VIDEO_COLOR_MATRIX | KIRINO_VIDEO_COLOR_RANGE,
                              8};
  KirinoVideoColorInterpretation result{};
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_OK);
  CHECK_EQ(result.codes.primaries, 1);
  CHECK_EQ(result.codes.transfer, 14);
  CHECK_EQ(result.codes.matrix, 5);
  CHECK_EQ(result.codes.range, 1);
  CHECK_EQ(result.inferred_fields, KIRINO_VIDEO_COLOR_PRIMARIES);
  CHECK_EQ(result.conflicting_fields, KIRINO_VIDEO_COLOR_RANGE);

  input.declared_fields &= ~KIRINO_VIDEO_COLOR_PRIMARIES;
  input.attached.transfer = 13;
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_OK);
  CHECK_EQ(result.inferred_fields, 0);
  CHECK_EQ(result.conflicting_fields, KIRINO_VIDEO_COLOR_TRANSFER | KIRINO_VIDEO_COLOR_RANGE);

  const auto canonical = kirino_video_color_canonical({5, 15, 5, 2});
  CHECK_EQ(canonical.primaries, 5);
  CHECK_EQ(canonical.transfer, 1);
  CHECK_EQ(canonical.matrix, 6);
  CHECK_EQ(canonical.range, 2);
}

static void fills_missing_codes_and_checks_hdr_format() {
  KirinoVideoColorInput input{{}, {0, 0, 0, 1}, 0, 8};
  KirinoVideoColorInterpretation result{};
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_OK);
  CHECK_EQ(result.codes.primaries, 1);
  CHECK_EQ(result.codes.transfer, 1);
  CHECK_EQ(result.codes.matrix, 1);
  CHECK_EQ(result.inferred_fields, KIRINO_VIDEO_COLOR_PRIMARIES | KIRINO_VIDEO_COLOR_TRANSFER |
                                       KIRINO_VIDEO_COLOR_MATRIX | KIRINO_VIDEO_COLOR_RANGE);

  input.attached.transfer = 18;
  input.bit_depth = 10;
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_OK);
  CHECK_EQ(result.codes.primaries, 9);
  CHECK_EQ(result.codes.matrix, 9);
  CHECK_EQ(result.codes.transfer, 18);

  input.bit_depth = 8;
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_UNSUPPORTED);
  CHECK_EQ(result.codes.transfer, 0);
  input.bit_depth = 10;
  input.declared.primaries = 1;
  input.declared_fields = KIRINO_VIDEO_COLOR_PRIMARIES;
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_UNSUPPORTED);
  input.attached.range = 0;
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_INVALID_DATA);

  input = {{0, 0, 8, 0}, {1, 1, 1, 1}, KIRINO_VIDEO_COLOR_MATRIX, 8};
  CHECK_EQ(kirino_video_color_resolve(&input, &result), KIRINO_UNSUPPORTED);
}

static void selects_matrix_and_code_range() {
  KirinoVideoYCbCrCoefficients coefficients{};
  CHECK_EQ(kirino_video_ycbcr_coefficients(5, 1, 8, &coefficients), KIRINO_OK);
  const auto bt601 = coefficients.rgb_to_ycbcr.row0;
  CHECK(std::abs(bt601.x - 0.299f) < 1e-6f);
  CHECK(std::abs(bt601.z - 0.114f) < 1e-6f);
  CHECK_EQ(coefficients.y_offset, 16.0f);
  CHECK_EQ(coefficients.y_span, 219.0f);
  CHECK_EQ(coefficients.chroma_center, 128.0f);
  CHECK_EQ(coefficients.chroma_span, 224.0f);
  CHECK_EQ(kirino_video_ycbcr_coefficients(6, 1, 8, &coefficients), KIRINO_OK);
  CHECK_EQ(coefficients.rgb_to_ycbcr.row0.x, bt601.x);

  CHECK_EQ(kirino_video_ycbcr_coefficients(9, 1, 10, &coefficients), KIRINO_OK);
  CHECK(std::abs(coefficients.rgb_to_ycbcr.row0.x - 0.2627f) < 1e-6f);
  CHECK(std::abs(coefficients.rgb_to_ycbcr.row0.z - 0.0593f) < 1e-6f);
  CHECK_EQ(coefficients.y_offset, 64.0f);
  CHECK_EQ(coefficients.y_span, 876.0f);
  CHECK_EQ(coefficients.chroma_center, 512.0f);
  CHECK_EQ(coefficients.chroma_span, 896.0f);
  CHECK_EQ(coefficients.code_max, 1023.0f);

  CHECK_EQ(kirino_video_ycbcr_coefficients(1, 2, 8, &coefficients), KIRINO_OK);
  CHECK(std::abs(coefficients.rgb_to_ycbcr.row0.x - 0.2126f) < 1e-6f);
  CHECK_EQ(coefficients.y_offset, 0.0f);
  CHECK_EQ(coefficients.y_span, 255.0f);
  CHECK_EQ(coefficients.chroma_span, 255.0f);
  CHECK_EQ(kirino_video_ycbcr_coefficients(8, 2, 8, &coefficients), KIRINO_UNSUPPORTED);
  CHECK_EQ(kirino_video_ycbcr_coefficients(1, 2, 0, &coefficients), KIRINO_INVALID_DATA);
}

static void selects_linear_primaries_transform() {
  KirinoVideoColorMatrix matrix{};
  CHECK_EQ(kirino_video_linear_gamut(1, 1, &matrix), KIRINO_OK);
  CHECK_EQ(matrix.row0.x, 1.0f);
  CHECK_EQ(matrix.row0.y, 0.0f);
  CHECK_EQ(kirino_video_linear_gamut(5, 1, &matrix), KIRINO_OK);
  CHECK(std::abs(matrix.row0.x - 1.0440432f) < 1e-6f);
  CHECK_EQ(kirino_video_linear_gamut(6, 1, &matrix), KIRINO_OK);
  CHECK(std::abs(matrix.row1.y - 0.9657929f) < 1e-6f);
  CHECK_EQ(kirino_video_linear_gamut(9, 1, &matrix), KIRINO_OK);
  CHECK(std::abs(matrix.row0.x - 1.6604910f) < 1e-6f);
  CHECK_EQ(kirino_video_linear_gamut(1, 9, &matrix), KIRINO_OK);
  CHECK(std::abs(matrix.row0.x - 0.6274f) < 1e-6f);
  CHECK_EQ(kirino_video_linear_gamut(1, 8, &matrix), KIRINO_UNSUPPORTED);
}

int main() {
  preserves_declared_codes_and_reports_conflicts();
  fills_missing_codes_and_checks_hdr_format();
  selects_matrix_and_code_range();
  selects_linear_primaries_transform();
}
