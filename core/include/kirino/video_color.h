/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_VIDEO_COLOR_H
#define KIRINO_VIDEO_COLOR_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
  KIRINO_VIDEO_COLOR_PRIMARIES = 1u,
  KIRINO_VIDEO_COLOR_TRANSFER = 2u,
  KIRINO_VIDEO_COLOR_MATRIX = 4u,
  KIRINO_VIDEO_COLOR_RANGE = 8u
};

typedef struct {
  uint16_t primaries, transfer, matrix; /* CICP codes, zero when unknown. */
  uint8_t range;                        /* 0 unknown, 1 limited, 2 full. */
} KirinoVideoColorCodes;

typedef struct {
  KirinoVideoColorCodes declared, attached;
  /* Presence in the source record, including an explicit unknown value. */
  uint8_t declared_fields;
  uint8_t bit_depth;
} KirinoVideoColorInput;

typedef struct {
  KirinoVideoColorCodes codes;
  uint8_t inferred_fields, conflicting_fields;
} KirinoVideoColorInterpretation;

/* Equivalence for comparing color functions and writing format tags. */
KirinoVideoColorCodes kirino_video_color_canonical(KirinoVideoColorCodes);
/* Requires an 8/10-bit storage format and its range in attached.range. */
KirinoStatus kirino_video_color_resolve(const KirinoVideoColorInput *,
                                        KirinoVideoColorInterpretation *);

typedef struct {
  float x, y, z;
} KirinoVideoColorRow;

typedef struct {
  KirinoVideoColorRow row0, row1, row2;
} KirinoVideoColorMatrix;

typedef struct {
  KirinoVideoColorMatrix rgb_to_ycbcr;
  float y_offset, y_span, chroma_center, chroma_span, code_max;
} KirinoVideoYCbCrCoefficients;

/* Matrix operates on normalized R'G'B' and yields Y' and signed Cb/Cr. */
KirinoStatus kirino_video_ycbcr_coefficients(uint16_t matrix, uint8_t range, uint8_t bit_depth,
                                             KirinoVideoYCbCrCoefficients *);
/* Linear RGB transforms to BT.709, BT.709 to BT.2020, or identity for known primaries. */
KirinoStatus kirino_video_linear_gamut(uint16_t source, uint16_t destination,
                                       KirinoVideoColorMatrix *);

#ifdef __cplusplus
}
#endif
#endif
