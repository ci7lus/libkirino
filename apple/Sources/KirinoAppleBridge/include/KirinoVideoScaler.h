/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_VIDEO_SCALER_H
#define KIRINO_VIDEO_SCALER_H
#include "KirinoFrameBridge.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
  bool required;
  int32_t width, height;
  CGRect clean_aperture;
} KirinoAppleVideoScaleLayout;

typedef struct {
  KirinoVideoMetadata video;
  CGRect clean_aperture;
} KirinoAppleVideoSourceMetadata;

/* minimum_height zero preserves the source without new metadata validation. */
KirinoStatus kirino_apple_video_scale_layout(CMSampleBufferRef, uint32_t minimum_height,
                                             KirinoAppleVideoScaleLayout *);
/* AGAIN means no pre-scale provenance is attached. */
KirinoStatus kirino_apple_video_source_metadata(CMSampleBufferRef,
                                                KirinoAppleVideoSourceMetadata *);
typedef struct KirinoAppleVideoScaleBudget KirinoAppleVideoScaleBudget;
typedef struct KirinoAppleVideoScaler KirinoAppleVideoScaler;

typedef struct {
  size_t live_frames, live_bytes, cache_bytes, peak_bytes;
} KirinoAppleVideoScaleUsage;

KirinoStatus kirino_apple_video_scale_budget_create(size_t max_frames, size_t max_live_bytes,
                                                    size_t max_cache_bytes,
                                                    KirinoAppleVideoScaleBudget **);
void kirino_apple_video_scale_budget_retain(KirinoAppleVideoScaleBudget *);
void kirino_apple_video_scale_budget_release(KirinoAppleVideoScaleBudget *);
void kirino_apple_video_scale_budget_usage(const KirinoAppleVideoScaleBudget *,
                                           KirinoAppleVideoScaleUsage *);
/* Single-threaded per scaler. Previously transferred samples survive reset/destroy. */
KirinoStatus kirino_apple_video_scaler_create(uint32_t minimum_height, size_t max_frame_bytes,
                                              KirinoAppleVideoScaleBudget *,
                                              KirinoAppleVideoScaler **);
void kirino_apple_video_scaler_reset(KirinoAppleVideoScaler *);
void kirino_apple_video_scaler_destroy(KirinoAppleVideoScaler *);
/* Success transfers one reference; a no-op retains the source. AGAIN is capacity pressure. */
KirinoStatus kirino_apple_video_scaler_copy(KirinoAppleVideoScaler *, CMSampleBufferRef,
                                            CMSampleBufferRef *, size_t *bytes,
                                            KirinoAppleFailureDetail *);
#ifdef __cplusplus
}
#endif
#endif
