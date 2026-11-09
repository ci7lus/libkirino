/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_COMMERCIAL_H
#define KIRINO_COMMERCIAL_H
#include "decode.h"
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Records silences heard in decoded audio. Thread-safe: a worker may feed a
 * detector while another thread reads it. Times are media microseconds. */
typedef struct KirinoCommercialDetector KirinoCommercialDetector;
KirinoStatus kirino_commercial_detector_create(KirinoCommercialDetector **);
void kirino_commercial_detector_release(KirinoCommercialDetector *);
/* Change of source, service, audio track, or timeline. Clears everything. */
void kirino_commercial_detector_reset(KirinoCommercialDetector *);
/* A seek. Keeps entries. Later entries are not linked to earlier ones. */
void kirino_commercial_detector_begin_range(KirinoCommercialDetector *);
/* Audio frames only; a frame without a valid pts or a known sample format is
 * ignored. The frame is read during the call and not retained. */
void kirino_commercial_detector_feed_audio(KirinoCommercialDetector *, const KirinoFrameView *);
/* Newest first, at most 45 s before position_us. Returns the count written. */
size_t kirino_commercial_detector_anchors(const KirinoCommercialDetector *, int64_t position_us,
                                          int64_t *out, size_t capacity);
#ifdef __cplusplus
}
#endif
#endif
