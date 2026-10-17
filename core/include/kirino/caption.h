/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_CAPTION_H
#define KIRINO_CAPTION_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoCaption KirinoCaption;
typedef struct KirinoCaptionImage KirinoCaptionImage;

/* Zero limits select defaults. One handle is one serialized B24 track.
 * language_tag is tag + 1 (1..8); zero selects the first supported language.
 * Resource limits cover retained payload, not allocator or font caches. */
typedef struct {
  uint64_t epoch;
  uint8_t language_tag;
  size_t max_input_bytes, max_retained_bytes, max_captions;
  size_t max_image_bytes, max_regions;
} KirinoCaptionConfig;

typedef struct {
  int32_t x, y, width, height;
  size_t stride, size;
  const uint8_t *rgba; /* premultiplied RGBA8888, top row first */
} KirinoCaptionRegionView;

typedef struct {
  uint64_t epoch;
  KirinoTime start, end; /* end.valid=false for an indefinite interval */
  int32_t width, height;
  uint32_t language; /* ISO 639-2, packed as three bytes; zero unknown */
  const KirinoCaptionRegionView *regions;
  size_t region_count;
} KirinoCaptionImageView;

KirinoStatus kirino_caption_create(const KirinoCaptionConfig *, KirinoCaption **);
KirinoStatus kirino_caption_feed(KirinoCaption *, const KirinoPacket *);
KirinoStatus kirino_caption_render(KirinoCaption *, KirinoTime, int32_t width, int32_t height,
                                   KirinoCaptionImage **);
void kirino_caption_reset(KirinoCaption *, uint64_t epoch);
void kirino_caption_destroy(KirinoCaption *);
const KirinoCaptionImageView *kirino_caption_image_view(const KirinoCaptionImage *);
void kirino_caption_image_retain(KirinoCaptionImage *);
void kirino_caption_image_release(KirinoCaptionImage *);
#ifdef __cplusplus
}
#endif
#endif
