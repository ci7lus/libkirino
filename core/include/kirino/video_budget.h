/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_VIDEO_BUDGET_H
#define KIRINO_VIDEO_BUDGET_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoVideoBudget KirinoVideoBudget;

typedef struct {
  /* max_images includes picture tickets and conservative cache slots. */
  size_t max_image_bytes, max_bytes, max_images;
} KirinoVideoLimits;

typedef struct {
  size_t images, cache_images, image_bytes, workspace_bytes, cache_bytes, peak_bytes;
} KirinoVideoUsage;

/* NULL limits select finite defaults. Producers retain the shared state.
 * Charges cover admitted owned backing and reservations, not opaque framework
 * workspace or process RSS. Retained output keeps its backing charged. Usage
 * is reserved capacity, including conservative cache/live overlap, not an exact
 * count of physical platform images. cache_images is a subset of images. */
KirinoStatus kirino_video_budget_create(const KirinoVideoLimits *, KirinoVideoBudget **);
void kirino_video_budget_retain(KirinoVideoBudget *);
void kirino_video_budget_release(KirinoVideoBudget *);
void kirino_video_budget_usage(const KirinoVideoBudget *, KirinoVideoUsage *);
KirinoVideoLimits kirino_video_default_limits(void);
#ifdef __cplusplus
}
#endif
#endif
