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
typedef struct KirinoAppleVideoScaler KirinoAppleVideoScaler;
/* Single-threaded per scaler. Previously transferred samples survive reset/destroy. */
KirinoStatus kirino_apple_video_scaler_create(uint32_t minimum_height, size_t max_frame_bytes,
                                              KirinoVideoBudget *, KirinoAppleVideoScaler **);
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
